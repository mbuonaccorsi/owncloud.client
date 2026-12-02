// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

/*
 * The File Provider read path end to end, in one process: FolderMan creates the folders; the mac plugin, loaded
 * from its module as in the app, attaches their Spaces to the account's DomainController, which sets up a loopback
 * domain (OWNCLOUD_FILEPROVIDER_TEST_ROOT) and serves the Spaces with SpaceBackend against the account's FakeAM.
 * The test plays the extension: it calls the BackendService the domain serves, as the XPC adapter would.
 *
 * The module has its own copies of the plugin's classes (and of SQLite). The test finds the controller through
 * VfsMac::domainController() and uses it only through BackendService's virtual functions, DomainController::host()
 * and the loopback host's call log; it never opens the store.
 */

#include "backendservice.h"
#include "conflictpolicy.h"
#include "domaincontroller.h"
#include "fileproviderhost_loopback.h"
#include "fptypes.h"
#include "spacebackend.h"

#include "accountstate.h"
#include "common/vfs.h"
#include "connectionvalidator.h"
#include "folderman.h"
#include "libsync/graphapi/spacesmanager.h"
#include "theme.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QThread>
#include <QtTest>

#include <fcntl.h>
#include <memory>
#include <unistd.h>

using namespace OCC;
using namespace OCC::FileProvider;

namespace {

const char testRootEnv[] = "OWNCLOUD_FILEPROVIDER_TEST_ROOT";
/// one full page of a folder listing and a few more
constexpr int docsCount = SpaceBackend::DefaultPageSize + 5;

struct Drive
{
    QString id;
    /// the Space's display name, which names the folder
    QString name;
    QUrl webDavUrl;
    QString etag;
};

/// FakeGetReply, reporting its download progress (as a real reply does) before it answers.
class ProgressGetReply : public FakeGetReply
{
    Q_OBJECT

public:
    using FakeGetReply::FakeGetReply;

    void respond() override
    {
        if (state == State::Ok) {
            Q_EMIT downloadProgress(fileInfo->contentSize, fileInfo->contentSize);
        }
        FakeGetReply::respond();
    }
};

/** The PROPFIND reply of the fake server for one request, held back until release().
 *
 * Stands in for a slow server: the request is in flight, its job waits. release() answers it as the
 * fake server would (207 with the listing), or with a 503 when the gate was set to fail. A request
 * aborted meanwhile (a stopped Space) stays aborted: release() does nothing then, as for a real reply.
 */
class GateReply : public FakeReply
{
    Q_OBJECT

public:
    GateReply(FakeAM *am, QNetworkAccessManager::Operation op, const QNetworkRequest &request, bool fails)
        : FakeReply(am)
        , _am(am)
        , _fails(fails)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(op);
        open(QIODevice::ReadOnly);
    }

    void release()
    {
        if (isFinished() || _released) {
            return;
        }
        _released = true;
        if (_fails) {
            setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 503);
            setError(InternalServerError, QStringLiteral("Fake 503"));
            Q_EMIT metaDataChanged();
            checkedFinished();
            return;
        }
        auto *inner = new FakePropfindReply(_am->currentRemoteState(), operation(), request(), this);
        connect(inner, &QNetworkReply::finished, this, [this, inner] {
            _payload = inner->readAll();
            setAttribute(QNetworkRequest::HttpStatusCodeAttribute, inner->attribute(QNetworkRequest::HttpStatusCodeAttribute));
            setHeader(QNetworkRequest::ContentLengthHeader, _payload.size());
            setHeader(QNetworkRequest::ContentTypeHeader, inner->header(QNetworkRequest::ContentTypeHeader));
            if (inner->error() != NoError) {
                setError(inner->error(), inner->errorString());
            }
            Q_EMIT metaDataChanged();
            if (!_payload.isEmpty()) {
                Q_EMIT readyRead();
            }
            checkedFinished();
        });
    }

    qint64 bytesAvailable() const override { return _payload.size() + QIODevice::bytesAvailable(); }

    qint64 readData(char *data, qint64 maxlen) override
    {
        const qint64 len = std::min<qint64>(_payload.size(), maxlen);
        memcpy(data, _payload.constData(), static_cast<size_t>(len));
        _payload.remove(0, static_cast<int>(len));
        return len;
    }

private:
    FakeAM *_am;
    bool _fails;
    bool _released = false;
    QByteArray _payload;
};

/** What the tests watch of the fake server, and the one request they hold back (see GateReply).
 *
 * Active once serveDrives() ran for the account.
 */
struct ServerWatch
{
    /// PROPFINDs by Space-relative path, without a trailing slash
    QHash<QString, int> propfinds;
    /// every WebDAV request
    int requests = 0;
    /// the next PROPFIND of this path is held back
    QString holdPath;
    bool holdFails = false;
    /// ... the first one after a PUT, when set with holdAfterPut()
    bool holdAfterAPut = false;
    int puts = 0;
    QList<QPointer<GateReply>> held;

    void hold(const QString &path, bool fails = false)
    {
        holdPath = path;
        holdFails = fails;
        holdAfterAPut = false;
    }
    /// holds the first PROPFIND of the path that comes after a PUT (the listing of what was just uploaded)
    void holdAfterPut(const QString &path)
    {
        hold(path);
        holdAfterAPut = true;
        puts = 0;
    }
    int attempts(const QString &path) const { return propfinds.value(path); }
    /// the held replies still waiting
    int waiting() const
    {
        return std::count_if(held.cbegin(), held.cend(), [](const QPointer<GateReply> &reply) { return reply && !reply->isFinished(); });
    }
    void releaseAll()
    {
        const auto replies = held;
        for (const auto &reply : replies) {
            if (reply) {
                reply->release();
            }
        }
    }
};

ServerWatch &server()
{
    static ServerWatch watch;
    return watch;
}

/// Runs the event loop for ms without delivering deferred deletes (QTest::qWait does), so that objects still being shut down stay inspectable.
void spin(int ms)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(2);
    }
}

/// Waits until the fake server has been quiet for a moment (the scans after a start are done).
void settle()
{
    int seen = -1;
    while (seen != server().requests) {
        seen = server().requests;
        spin(80);
    }
}

/** Serves GET /graph/v1.0/me/drives with one project drive per entry, so the account's SpacesManager gets real spaces.
 *
 * Downloads report their progress.
 */
bool serveDrives(Account *account, const QList<Drive> &drives)
{
    auto *am = dynamic_cast<FakeAM *>(account->accessManager());
    if (!am) {
        return false;
    }
    QJsonArray value;
    for (const auto &drive : drives) {
        value.append(QJsonObject{{QStringLiteral("id"), drive.id}, {QStringLiteral("name"), drive.name},
            {QStringLiteral("driveType"), QStringLiteral("project")},
            {QStringLiteral("root"),
                QJsonObject{{QStringLiteral("id"), drive.id}, {QStringLiteral("eTag"), drive.etag}, {QStringLiteral("webDavUrl"), drive.webDavUrl.toString()}}}});
    }
    const QByteArray json = QJsonDocument(QJsonObject{{QStringLiteral("value"), value}}).toJson();
    am->setOverride([am, json](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
        if (op == QNetworkAccessManager::GetOperation && request.url().path().endsWith(QLatin1String("/graph/v1.0/me/drives"))) {
            return new FakePayloadReply(op, request, json, am);
        }
        if (!getFilePathFromUrl(request.url()).isEmpty()) {
            auto &watch = server();
            ++watch.requests;
            if (op == QNetworkAccessManager::PutOperation || request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == QByteArrayLiteral("PUT")) {
                ++watch.puts;
            }
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == QByteArrayLiteral("PROPFIND")) {
                QString path = getFilePathFromUrl(request.url());
                while (path.endsWith(QLatin1Char('/'))) {
                    path.chop(1);
                }
                ++watch.propfinds[path];
                if (!watch.holdPath.isEmpty() && path == watch.holdPath && (!watch.holdAfterAPut || watch.puts > 0)) {
                    watch.holdPath.clear();
                    auto *gate = new GateReply(am, op, request, watch.holdFails);
                    watch.held.append(gate);
                    return gate;
                }
            }
        }
        if (op == QNetworkAccessManager::GetOperation && !getFilePathFromUrl(request.url()).isEmpty()) {
            return new ProgressGetReply(am->currentRemoteState(), op, request, am);
        }
        return nullptr;
    });
    return true;
}

FakeAM *fakeAm(Account *account)
{
    return static_cast<FakeAM *>(account->accessManager());
}

/// Two Spaces as two folders of the fake server: A with a big folder and a file, B with a file.
FileInfo remoteTree()
{
    FileInfo root;
    root.mkdir(QStringLiteral("A"));
    root.mkdir(QStringLiteral("A/docs"));
    for (int i = 0; i < docsCount; ++i) {
        root.insert(QStringLiteral("A/docs/f%1.txt").arg(i, 3, 10, QLatin1Char('0')), quint64(10));
    }
    root.insert(QStringLiteral("A/readme.txt"), quint64(32), 'R');
    root.mkdir(QStringLiteral("B"));
    root.insert(QStringLiteral("B/project.txt"), quint64(8), 'P');
    return root;
}

QUrl spaceUrl(Account *account, const QString &dir)
{
    return Utility::concatUrlPath(account->davUrl(), dir);
}

/// The plugin's controller of a folder's account, reached through the folder's VfsMac (see the file comment).
struct Domain
{
    QPointer<QObject> controller;

    BackendService *backend() const { return static_cast<DomainController *>(controller.data()); }
    LoopbackFileProviderHost *host() const { return static_cast<LoopbackFileProviderHost *>(static_cast<DomainController *>(controller.data())->host()); }
};

Domain domainOf(Folder *folder)
{
    QObject *controller = nullptr;
    if (!QMetaObject::invokeMethod(&folder->vfs(), "domainController", Qt::DirectConnection, Q_RETURN_ARG(QObject *, controller))) {
        return {};
    }
    return {controller};
}

// The extension's calls. Each result is done once its completion ran; the completions may come later (network).

struct Listing
{
    bool done = false;
    Error error;
    QList<Item> items;
    QByteArray nextPage;
};

std::shared_ptr<Listing> enumerate(BackendService *backend, const QString &containerId, const QByteArray &page = {})
{
    auto result = std::make_shared<Listing>();
    backend->enumerateItems(containerId, page, [result](const Error &error, const QList<Item> &items, const QByteArray &nextPage) {
        *result = {true, error, items, nextPage};
    });
    return result;
}

struct Lookup
{
    bool done = false;
    Error error;
    Item item;
};

std::shared_ptr<Lookup> itemFor(BackendService *backend, const QString &id)
{
    auto result = std::make_shared<Lookup>();
    backend->itemForIdentifier(id, [result](const Error &error, const Item &item) { *result = {true, error, item}; });
    return result;
}

std::shared_ptr<Lookup> fetch(BackendService *backend, const QString &id, int fd, const QString &transferId)
{
    auto result = std::make_shared<Lookup>();
    backend->fetchContents(id, {}, fd, transferId, [result](const Error &error, const Item &item) { *result = {true, error, item}; });
    return result;
}

struct Anchor
{
    bool done = false;
    Error error;
    QByteArray anchor;
};

std::shared_ptr<Anchor> currentAnchor(BackendService *backend)
{
    auto result = std::make_shared<Anchor>();
    backend->currentSyncAnchor(workingSetId(), [result](const Error &error, const QByteArray &anchor) { *result = {true, error, anchor}; });
    return result;
}

struct Changes
{
    bool done = false;
    Error error;
    QList<Item> updated;
    QStringList deleted;
    QByteArray newAnchor;
    bool moreComing = false;
};

std::shared_ptr<Changes> changesSince(BackendService *backend, const QByteArray &anchor)
{
    auto result = std::make_shared<Changes>();
    backend->enumerateChanges(workingSetId(), anchor, 1000,
        [result](const Error &error, const QList<Item> &updated, const QStringList &deleted, const QByteArray &newAnchor, bool moreComing) {
            *result = {true, error, updated, deleted, newAnchor, moreComing};
        });
    return result;
}

struct Written
{
    bool done = false;
    Error error;
    Item item;
    bool shouldFetchContent = false;
};

std::shared_ptr<Written> create(BackendService *backend, const Item &itemTemplate, int fd, const QString &transferId)
{
    auto result = std::make_shared<Written>();
    const quint64 fields = ItemField::Filename | ItemField::ParentItemIdentifier | (fd >= 0 ? ItemField::Contents : 0);
    backend->createItem(itemTemplate, fields, fd, 0, transferId,
        [result](const Error &error, const Item &item, quint64, bool shouldFetchContent) { *result = {true, error, item, shouldFetchContent}; });
    return result;
}

std::shared_ptr<Written> modify(BackendService *backend, const Item &item, quint64 changedFields, int fd, const QString &transferId)
{
    auto result = std::make_shared<Written>();
    backend->modifyItem(item, {item.contentVersion, item.metadataVersion}, changedFields, fd, 0, transferId,
        [result](const Error &error, const Item &item, quint64, bool shouldFetchContent) { *result = {true, error, item, shouldFetchContent}; });
    return result;
}

struct Removal
{
    bool done = false;
    Error error;
};

std::shared_ptr<Removal> remove(BackendService *backend, const QString &id, const ItemVersion &baseVersion, quint64 options = 0)
{
    auto result = std::make_shared<Removal>();
    backend->deleteItem(id, baseVersion, options, [result](const Error &error) { *result = {true, error}; });
    return result;
}

/// The extension's read handle on a file with these bytes; -1 on failure. The file stays until the test ends.
int sourceFile(const QByteArray &content)
{
    static QTemporaryDir dir;
    static int counter = 0;
    const QString path = dir.filePath(QStringLiteral("source%1").arg(++counter));
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(content) != content.size()) {
        return -1;
    }
    file.close();
    return ::open(QFile::encodeName(path).constData(), O_RDONLY);
}

template <typename Result>
bool waitFor(const std::shared_ptr<Result> &result)
{
    return QTest::qWaitFor([&result] { return result->done; }, 10000);
}

/// The domain's root listing (answered at once, from the store).
QList<Item> rootListing(BackendService *backend)
{
    const auto listing = enumerate(backend, rootContainerId());
    return listing->done && !listing->error ? listing->items : QList<Item>();
}

std::optional<Item> byName(const QList<Item> &items, const QString &name)
{
    for (const auto &item : items) {
        if (item.name == name) {
            return item;
        }
    }
    return {};
}

QStringList names(const QList<Item> &items)
{
    QStringList out;
    for (const auto &item : items) {
        out.append(item.name);
    }
    out.sort();
    return out;
}

QString itemsDbPath(Account *account)
{
    return accountDataDir(account->uuid()) + QStringLiteral("items.db");
}

QString workingSetSignal()
{
    return QStringLiteral("signalEnumerator(%1)").arg(workingSetId());
}

void processDeferredDeletes()
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

}

class TestFpIntegration : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir _testRoot = TestUtils::createTempDir();
    /// set by testAppQuit(), see init()
    bool _quitEmitted = false;

    Folder *addFolder(AccountState *accountState, const QUrl &davUrl, const QString &spaceId, const QString &displayName)
    {
        FolderMan::SyncConnectionDescription description;
        description.davUrl = davUrl;
        description.spaceId = spaceId;
        description.remotePath = QStringLiteral("/");
        description.displayName = displayName;
        description.useVirtualFiles = true;
        description.sortPriority = 0;
        // a File Provider folder's Space starts only while the account is Connected; the test accounts stay Connecting.
        // Setting up: no server-settings fetch (a second Connected would hit Q_ASSERT(_fetchServerSettingsRunner == nullptr))
        accountState->setSettingUp(true);
        QMetaObject::invokeMethod(accountState, "slotConnectionValidatorResult", Qt::DirectConnection,
            Q_ARG(OCC::ConnectionValidator::Status, OCC::ConnectionValidator::Connected), Q_ARG(QStringList, QStringList()));
        FolderMan *folderMan = TestUtils::folderMan();
        folderMan->addFolderFromGui(accountState, description);
        return folderMan->folder(accountState->account()->uuid(), spaceId);
    }

    QString domainRoot(Account *account) const
    {
        return QDir(_testRoot.path()).filePath(account->uuid().toString(QUuid::WithoutBraces)) + QLatin1Char('/');
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(_testRoot.isValid());
        qputenv(testRootEnv, _testRoot.path().toUtf8());
        QCOMPARE(VfsPluginManager::instance().preferredVfsModeForNewFolders(), Vfs::MacFileProvider);
    }

    void cleanupTestCase() { qunsetenv(testRootEnv); }

    /** testAppQuit has to be the last test of the file: it shuts FolderMan down and emits aboutToQuit for good,
     * after which no folder can be added any more. Declare new tests above it; this fails any that runs after it.
     */
    void init()
    {
        QVERIFY2(!_quitEmitted, "testAppQuit() shut the application down: it must be the last test of the file");
        server() = {};
    }

    /// Add a folder, list the domain, a Space and a paged folder, read a file, then a remote change reaches the change feed.
    void testReadPathEndToEnd()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        const QUrl urlA = spaceUrl(account, QStringLiteral("A"));
        QVERIFY(serveDrives(account, {{QStringLiteral("space-a"), QStringLiteral("Personal"), urlA, QStringLiteral("\"1\"")}}));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-a")));

        Folder *folder = addFolder(accountState.get(), urlA, QStringLiteral("space-a"), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QCOMPARE(folder->vfs().filesystemRoot(), domainRoot(account) + QStringLiteral("Personal/"));
        QCOMPARE(folder->userVisiblePath(), folder->vfs().filesystemRoot());
        QVERIFY(!folder->canSync());

        // the domain is set up and served
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        LoopbackFileProviderHost *host = domain.host();
        QVERIFY(host);
        QVERIFY(host->isDomainAdded());
        QCOMPARE(host->rootPath(), domainRoot(account));
        QCOMPARE(host->backend(), backend);
        QCOMPARE(host->calls().filter(QStringLiteral("addDomain(")).size(), 1);
        QVERIFY(QFileInfo::exists(itemsDbPath(account)));

        // the Space shows once its start (in the background) learned its root
        QTRY_COMPARE(rootListing(backend).size(), 1);
        const Item spaceRoot = rootListing(backend).first();
        QCOMPARE(spaceRoot.name, QStringLiteral("Personal"));
        QCOMPARE(spaceRoot.parentId, rootContainerId());
        QVERIFY(spaceRoot.isDir);
        const auto rootLookup = itemFor(backend, spaceRoot.id);
        QVERIFY(rootLookup->done);
        QVERIFY(!rootLookup->error);
        QCOMPARE(rootLookup->item, spaceRoot);

        // the Space's top level, listed from the server
        const auto top = enumerate(backend, spaceRoot.id);
        QVERIFY(waitFor(top));
        QVERIFY(!top->error);
        QVERIFY(top->nextPage.isEmpty());
        QCOMPARE(names(top->items), QStringList({QStringLiteral("docs"), QStringLiteral("readme.txt")}));
        const Item docs = *byName(top->items, QStringLiteral("docs"));
        const Item readme = *byName(top->items, QStringLiteral("readme.txt"));
        QVERIFY(docs.isDir);
        QCOMPARE(docs.parentId, spaceRoot.id);
        QCOMPARE(readme.size, 32);
        // writable, as its perms allow
        QVERIFY(readme.caps.testFlag(Capability::AllowsReading));
        QVERIFY(readme.caps.testFlag(Capability::AllowsWriting));
        QVERIFY(readme.caps.testFlag(Capability::AllowsDeleting));
        // a listed item is known by its id
        const auto readmeLookup = itemFor(backend, readme.id);
        QVERIFY(waitFor(readmeLookup));
        QCOMPARE(readmeLookup->item, readme);

        // a folder bigger than a page: two pages, every entry once
        const auto firstPage = enumerate(backend, docs.id);
        QVERIFY(waitFor(firstPage));
        QVERIFY(!firstPage->error);
        QCOMPARE(firstPage->items.size(), SpaceBackend::DefaultPageSize);
        QVERIFY(!firstPage->nextPage.isEmpty());
        const auto secondPage = enumerate(backend, docs.id, firstPage->nextPage);
        QVERIFY(waitFor(secondPage));
        QVERIFY(!secondPage->error);
        QVERIFY(secondPage->nextPage.isEmpty());
        QStringList listed = names(firstPage->items + secondPage->items);
        QCOMPARE(listed.size(), docsCount);
        listed.removeDuplicates();
        QCOMPARE(listed.size(), docsCount);
        QCOMPARE(listed.first(), QStringLiteral("f000.txt"));

        // the contents, into the extension's file, with progress reported to the extension
        QTemporaryFile target;
        QVERIFY(target.open());
        const int fd = ::open(QFile::encodeName(target.fileName()).constData(), O_WRONLY);
        QVERIFY(fd >= 0);
        const auto fetched = fetch(backend, readme.id, fd, QStringLiteral("transfer-1"));
        QVERIFY(waitFor(fetched));
        QVERIFY2(!fetched->error, qPrintable(fetched->error.message));
        QCOMPARE(fetched->item.id, readme.id);
        QVERIFY(target.seek(0));
        QCOMPARE(target.readAll(), QByteArray(32, 'R'));
        QVERIFY(!host->calls().filter(QStringLiteral("reportTransferProgress(transfer-1,")).isEmpty());

        // a remote change, announced the way the server does: the Space's etag changes
        const auto anchor = currentAnchor(backend);
        QVERIFY(anchor->done);
        QVERIFY(!anchor->error);
        const int signalsBefore = host->calls().count(workingSetSignal());
        fakeAm(account)->currentRemoteState().insert(QStringLiteral("A/new.txt"), quint64(5), 'N');
        fakeAm(account)->currentRemoteState().remove(QStringLiteral("A/readme.txt"));
        QVERIFY(serveDrives(account, {{QStringLiteral("space-a"), QStringLiteral("Personal"), urlA, QStringLiteral("\"2\"")}}));
        QSignalSpy spaceChanged(account->spacesManager(), &GraphApi::SpacesManager::spaceChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_COMPARE(spaceChanged.size(), 1);
        // the scan commits and tells the system
        QTRY_VERIFY(host->calls().count(workingSetSignal()) > signalsBefore);

        const auto changes = changesSince(backend, anchor->anchor);
        QVERIFY(changes->done);
        QVERIFY(!changes->error);
        QVERIFY(!changes->moreComing);
        QVERIFY(changes->newAnchor != anchor->anchor);
        const auto added = byName(changes->updated, QStringLiteral("new.txt"));
        QVERIFY(added);
        QCOMPARE(added->parentId, spaceRoot.id);
        QCOMPARE(added->size, 5);
        QVERIFY(changes->deleted.contains(readme.id));
        // and the item is gone
        const auto gone = itemFor(backend, readme.id);
        QVERIFY(waitFor(gone));
        QCOMPARE(gone->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(gone->error.missingId, readme.id);
        // nothing more to tell
        const auto none = changesSince(backend, changes->newAnchor);
        QVERIFY(none->done);
        QVERIFY(none->updated.isEmpty());
        QVERIFY(none->deleted.isEmpty());
    }

    /// Two folders of an account: one domain, a top-level folder each.
    void testTwoSpacesShareTheDomain()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        Folder *personal = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("A")), QStringLiteral("space-a"), QStringLiteral("Personal"));
        Folder *project = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("B")), QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(personal);
        QVERIFY(project);
        QTRY_VERIFY(personal->isReady());
        QTRY_VERIFY(project->isReady());
        QCOMPARE(personal->vfs().filesystemRoot(), domainRoot(account) + QStringLiteral("Personal/"));
        QCOMPARE(project->vfs().filesystemRoot(), domainRoot(account) + QStringLiteral("Project/"));

        const Domain domain = domainOf(personal);
        QVERIFY(domain.controller);
        QCOMPARE(domainOf(project).controller.data(), domain.controller.data());
        QCOMPARE(domain.host()->calls().filter(QStringLiteral("addDomain(")).size(), 1);
        BackendService *backend = domain.backend();

        QTRY_COMPARE(rootListing(backend).size(), 2);
        const auto roots = rootListing(backend);
        QCOMPARE(names(roots), QStringList({QStringLiteral("Personal"), QStringLiteral("Project")}));
        const Item projectRoot = *byName(roots, QStringLiteral("Project"));
        const auto listing = enumerate(backend, projectRoot.id);
        QVERIFY(waitFor(listing));
        QVERIFY(!listing->error);
        QCOMPARE(names(listing->items), QStringList({QStringLiteral("project.txt")}));
        // each Space's items stay in it
        QCOMPARE(listing->items.first().parentId, projectRoot.id);
    }

    /// The server can't be reached when the folder starts: the folder is ready all the same, the Space recovers later.
    void testAttachWhileTheServerIsUnreachable()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        // the Space's root answers 503 (the request may name it with or without a trailing slash)
        fakeAm(account)->errorPaths().insert(QStringLiteral("B"), 503);
        fakeAm(account)->errorPaths().insert(QStringLiteral("B/"), 503);

        Folder *folder = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("B")), QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(folder);
        QSignalSpy states(&folder->vfs(), &Vfs::backendStateChanged);
        QTRY_VERIFY(folder->isReady());
        QVERIFY(!folder->hasSetupError());
        QCOMPARE(folder->vfs().filesystemRoot(), domainRoot(account) + QStringLiteral("Project/"));

        // offline: reported, and the Space isn't listed (its root is unknown)
        QTRY_VERIFY(!states.isEmpty());
        QCOMPARE(states.last().first().value<Vfs::BackendState>(), Vfs::BackendState::Offline);
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        QVERIFY(rootListing(backend).isEmpty());

        // the server is back; the account goes offline and online again: the Space starts
        fakeAm(account)->errorPaths().clear();
        folder->vfs().setHostState(Vfs::HostState::Offline);
        folder->vfs().setHostState(Vfs::HostState::Online);
        QTRY_COMPARE(rootListing(backend).size(), 1);
        QTRY_COMPARE(states.last().first().value<Vfs::BackendState>(), Vfs::BackendState::Idle);
        const Item root = rootListing(backend).first();
        QCOMPARE(root.name, QStringLiteral("Project"));
        const auto listing = enumerate(backend, root.id);
        QVERIFY(waitFor(listing));
        QVERIFY(!listing->error);
        QCOMPARE(names(listing->items), QStringList({QStringLiteral("project.txt")}));
    }

    /// Removing the folders: the domain and the store go with the last one.
    void testRemovingTheLastFolderRemovesTheDomain()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        FolderMan *folderMan = TestUtils::folderMan();
        Folder *personal = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("A")), QStringLiteral("space-a"), QStringLiteral("Personal"));
        Folder *project = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("B")), QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(personal);
        QVERIFY(project);
        QTRY_VERIFY(personal->isReady());
        QTRY_VERIFY(project->isReady());
        const Domain domain = domainOf(personal);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        QPointer<QObject> host = domain.host();
        QTRY_COMPARE(rootListing(backend).size(), 2);

        // the first: its Space leaves with the domain, which keeps unsynced data (W5-A: no deletion is announced), and the domain
        // comes back for the other
        domain.host()->clearCalls();
        folderMan->removeFolderFromGui(personal);
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-a")));
        QCOMPARE(names(rootListing(backend)), QStringList({QStringLiteral("Project")}));
        QVERIFY(QFileInfo::exists(itemsDbPath(account)));
        QVERIFY(QFileInfo(domainRoot(account)).isDir());
        const QStringList first = domain.host()->calls();
        QCOMPARE(first.filter(QStringLiteral("removeDomain(")), QStringList({QStringLiteral("removeDomain(PreserveDirtyUserData)")}));
        QCOMPARE(first.filter(QStringLiteral("signalEnumerator(")).size(), 0);
        QCOMPARE(first.filter(QStringLiteral("addDomain(")).size(), 1);
        QCOMPARE(first.last(), QStringLiteral("connectBackend()"));
        QVERIFY(project->isReady());

        // the last: the domain is removed, keeping unsynced data, and the store deleted
        folderMan->removeFolderFromGui(project);
        QVERIFY(host);
        const QStringList calls = domain.host()->calls();
        QCOMPARE(calls.filter(QStringLiteral("removeDomain(")),
            QStringList({QStringLiteral("removeDomain(PreserveDirtyUserData)"), QStringLiteral("removeDomain(PreserveDirtyUserData)")}));
        QCOMPARE(calls.last(), QStringLiteral("connectBackend(nullptr)"));
        for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
            QVERIFY2(!QFileInfo::exists(itemsDbPath(account) + suffix), qPrintable(suffix));
        }
        QVERIFY(!QFileInfo::exists(domainRoot(account)));
        processDeferredDeletes();
        QVERIFY(!domain.controller);
        QVERIFY(!host);
    }

    /// The server is down when the folder starts and keeps failing: the retry timer tries again, until the Space starts.
    void testRetryTimerStartsTheSpace()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        // no drive list: no spaceChanged, the timer is the only thing that can start the Space again
        QVERIFY(serveDrives(account, {}));
        fakeAm(account)->errorPaths().insert(QStringLiteral("B"), 503);
        fakeAm(account)->errorPaths().insert(QStringLiteral("B/"), 503);

        Folder *folder = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("B")), QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(folder);
        QSignalSpy states(&folder->vfs(), &Vfs::backendStateChanged);
        QTRY_VERIFY(folder->isReady());
        QTRY_VERIFY(!states.isEmpty());
        const auto lastState = [&] { return states.last().first().value<Vfs::BackendState>(); };
        QCOMPARE(lastState(), Vfs::BackendState::Offline);
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        auto *controller = static_cast<DomainController *>(domain.controller.data());
        BackendService *backend = domain.backend();
        QCOMPARE(controller->startRetryInterval(), DomainController::defaultStartRetryInterval);

        // a running timer is restarted with the new interval: failing attempts keep coming, the Space stays offline and unlisted
        const int firstAttempts = server().attempts(QStringLiteral("B"));
        QVERIFY(firstAttempts >= 1);
        controller->setStartRetryInterval(std::chrono::milliseconds(20));
        QTRY_VERIFY(server().attempts(QStringLiteral("B")) >= firstAttempts + 3);
        QVERIFY(rootListing(backend).isEmpty());
        QCOMPARE(lastState(), Vfs::BackendState::Offline);

        // the server is back: the next attempt starts the Space, which is listed, reported idle and announced to the system
        const int signalsBefore = domain.host()->calls().count(workingSetSignal());
        fakeAm(account)->errorPaths().clear();
        QTRY_COMPARE(rootListing(backend).size(), 1);
        QTRY_COMPARE(lastState(), Vfs::BackendState::Idle);
        QVERIFY(domain.host()->calls().count(workingSetSignal()) > signalsBefore);
        const Item root = rootListing(backend).first();
        QCOMPARE(root.name, QStringLiteral("Project"));
        const auto listing = enumerate(backend, root.id);
        QVERIFY(waitFor(listing));
        QVERIFY(!listing->error);
        QCOMPARE(names(listing->items), QStringList({QStringLiteral("project.txt")}));

        // and the timer is done: no more attempts
        spin(150);
        const int settled = server().attempts(QStringLiteral("B"));
        const int reports = states.size();
        spin(150);
        QCOMPARE(server().attempts(QStringLiteral("B")), settled);
        QCOMPARE(states.size(), reports);
        QCOMPARE(lastState(), Vfs::BackendState::Idle);
    }

    /// With the timer out of the way, the server announcing the Space again (spaceChanged) starts it.
    void testSpaceChangedStartsTheSpace()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        const QUrl urlB = spaceUrl(account, QStringLiteral("B"));
        QVERIFY(serveDrives(account, {{QStringLiteral("space-b"), QStringLiteral("Project"), urlB, QStringLiteral("\"1\"")}}));
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-b")));
        fakeAm(account)->errorPaths().insert(QStringLiteral("B"), 503);
        fakeAm(account)->errorPaths().insert(QStringLiteral("B/"), 503);

        Folder *folder = addFolder(accountState.get(), urlB, QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(folder);
        QSignalSpy states(&folder->vfs(), &Vfs::backendStateChanged);
        QTRY_VERIFY(folder->isReady());
        QTRY_VERIFY(!states.isEmpty());
        QCOMPARE(states.last().first().value<Vfs::BackendState>(), Vfs::BackendState::Offline);
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        static_cast<DomainController *>(domain.controller.data())->setStartRetryInterval(std::chrono::hours(1));

        // the server is back, but nobody tells the Space
        fakeAm(account)->errorPaths().clear();
        const int attempts = server().attempts(QStringLiteral("B"));
        spin(150);
        QCOMPARE(server().attempts(QStringLiteral("B")), attempts);
        QVERIFY(rootListing(backend).isEmpty());

        // the drive list reports the Space changed: the Space starts
        QVERIFY(serveDrives(account, {{QStringLiteral("space-b"), QStringLiteral("Project"), urlB, QStringLiteral("\"2\"")}}));
        QSignalSpy spaceChanged(account->spacesManager(), &GraphApi::SpacesManager::spaceChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_COMPARE(spaceChanged.size(), 1);
        QTRY_COMPARE(rootListing(backend).size(), 1);
        QTRY_COMPARE(states.last().first().value<Vfs::BackendState>(), Vfs::BackendState::Idle);
        const auto listing = enumerate(backend, rootListing(backend).first().id);
        QVERIFY(waitFor(listing));
        QCOMPARE(names(listing->items), QStringList({QStringLiteral("project.txt")}));
        QVERIFY(server().attempts(QStringLiteral("B")) > attempts);
    }

    /// Requests into a Space whose start is in flight answer ServerUnreachable without touching the network, then are served.
    void testRequestsWaitForTheStart()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        QVERIFY(serveDrives(account, {}));
        Folder *folder = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("A")), QStringLiteral("space-a"), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        QTRY_COMPARE(rootListing(backend).size(), 1);
        const Item spaceRoot = rootListing(backend).first();
        const auto top = enumerate(backend, spaceRoot.id);
        QVERIFY(waitFor(top));
        const Item docs = *byName(top->items, QStringLiteral("docs"));
        const Item readme = *byName(top->items, QStringLiteral("readme.txt"));

        // the Space is detached and attached again (as the folder's Vfs does on a restart); its start waits for the server
        Vfs &vfs = folder->vfs();
        const VfsSetupParams params = vfs.params();
        QSignalSpy started(&vfs, &Vfs::started);
        settle();
        server().hold(QStringLiteral("A"));
        vfs.stop();
        vfs.start(params);
        QCOMPARE(started.size(), 1);
        QTRY_COMPARE(server().waiting(), 1);
        const int requests = server().requests;

        const auto lookup = itemFor(backend, readme.id);
        QVERIFY(lookup->done);
        QCOMPARE(lookup->error.code, ErrorCode::ServerUnreachable);
        const auto listing = enumerate(backend, docs.id);
        QVERIFY(listing->done);
        QCOMPARE(listing->error.code, ErrorCode::ServerUnreachable);

        const auto descriptor = [] { return ::open("/dev/null", O_RDONLY); };
        const auto isOpen = [](int fd) { return fcntl(fd, F_GETFD) != -1; };
        int fd = descriptor();
        const auto fetched = fetch(backend, readme.id, fd, QStringLiteral("transfer-1"));
        QVERIFY(fetched->done);
        QCOMPARE(fetched->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(!isOpen(fd));

        Item itemTemplate;
        itemTemplate.id = QStringLiteral("new-id");
        itemTemplate.parentId = docs.id;
        itemTemplate.name = QStringLiteral("new.txt");
        Error result{ErrorCode::None, {}, {}};
        fd = descriptor();
        backend->createItem(itemTemplate, ItemField::Contents, fd, 0, QStringLiteral("transfer-2"),
            [&](const Error &error, const Item &, quint64, bool) { result = error; });
        QCOMPARE(result.code, ErrorCode::ServerUnreachable);
        QVERIFY(!isOpen(fd));

        Item changed = readme;
        changed.name = QStringLiteral("renamed.txt");
        result = {};
        fd = descriptor();
        backend->modifyItem(changed, {}, ItemField::Filename | ItemField::Contents, fd, 0, QStringLiteral("transfer-3"),
            [&](const Error &error, const Item &, quint64, bool) { result = error; });
        QCOMPARE(result.code, ErrorCode::ServerUnreachable);
        QVERIFY(!isOpen(fd));

        result = {};
        backend->deleteItem(readme.id, {}, 0, [&](const Error &error) { result = error; });
        QCOMPARE(result.code, ErrorCode::ServerUnreachable);
        result = {};
        backend->performAction(QStringLiteral("action"), {readme.id}, [&](const Error &error) { result = error; });
        QCOMPARE(result.code, ErrorCode::ServerUnreachable);

        // the domain's own answers stay: the Space is listed and its root is known
        QCOMPARE(rootListing(backend), QList<Item>({spaceRoot}));
        QVERIFY(!itemFor(backend, spaceRoot.id)->error);
        QVERIFY(currentAnchor(backend)->anchor.size() > 0);
        QCOMPARE(server().requests, requests);

        // the server answers: the Space is started, and the same requests reach it
        server().releaseAll();
        QTRY_VERIFY(itemFor(backend, readme.id)->error.code != ErrorCode::ServerUnreachable);
        const auto served = itemFor(backend, readme.id);
        QVERIFY(!served->error);
        QCOMPARE(served->item, readme);
        const auto served2 = enumerate(backend, docs.id);
        QVERIFY(waitFor(served2));
        QVERIFY(!served2->error);
        QCOMPARE(served2->items.size(), SpaceBackend::DefaultPageSize);
        QTemporaryFile target;
        QVERIFY(target.open());
        fd = ::open(QFile::encodeName(target.fileName()).constData(), O_WRONLY);
        QVERIFY(fd >= 0);
        const auto contents = fetch(backend, readme.id, fd, QStringLiteral("transfer-4"));
        QVERIFY(waitFor(contents));
        QVERIFY2(!contents->error, qPrintable(contents->error.message));
        QVERIFY(target.seek(0));
        QCOMPARE(target.readAll(), QByteArray(32, 'R'));

        fd = sourceFile(QByteArray(7, 'N'));
        QVERIFY(fd >= 0);
        const auto created = create(backend, itemTemplate, fd, QStringLiteral("transfer-5"));
        QVERIFY(waitFor(created));
        QVERIFY2(!created->error, qPrintable(created->error.message));
        QVERIFY(!isOpen(fd));
        QCOMPARE(created->item.name, QStringLiteral("new.txt"));
        QCOMPARE(created->item.parentId, docs.id);
        const auto deleted = remove(backend, readme.id, {readme.contentVersion, readme.metadataVersion});
        QVERIFY(waitFor(deleted));
        QVERIFY2(!deleted->error, qPrintable(deleted->error.message));
        QVERIFY(!fakeAm(account)->currentRemoteState().find(QStringLiteral("A/readme.txt")));
        // pinning is not there yet
        result = {};
        backend->performAction(QStringLiteral("action"), {readme.id}, [&](const Error &error) { result = error; });
        QCOMPARE(result.code, ErrorCode::NoSuchItem);
        backend->performAction(QStringLiteral("action"), {docs.id}, [&](const Error &error) { result = error; });
        QCOMPARE(result.code, ErrorCode::Unsupported);
    }

    /// The write path through the domain: create, edit, rename, move and delete reach the server; a later scan tells nothing new.
    void testWritePathEndToEnd()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        const QUrl urlB = spaceUrl(account, QStringLiteral("B"));
        QVERIFY(serveDrives(account, {{QStringLiteral("space-b"), QStringLiteral("Project"), urlB, QStringLiteral("\"1\"")}}));
        fakeAm(account)->setHonourIfMatch(true);
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-b")));
        Folder *folder = addFolder(accountState.get(), urlB, QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        LoopbackFileProviderHost *host = domain.host();
        QTRY_COMPARE(rootListing(backend).size(), 1);
        const Item spaceRoot = rootListing(backend).first();
        // the Space's folder takes new items, but is not renamed, moved or deleted
        QVERIFY(spaceRoot.caps.testFlag(Capability::AllowsAddingSubItems));
        QVERIFY(!spaceRoot.caps.testFlag(Capability::AllowsRenaming));
        QVERIFY(!spaceRoot.caps.testFlag(Capability::AllowsDeleting));
        const auto top = enumerate(backend, spaceRoot.id);
        QVERIFY(waitFor(top));
        QCOMPARE(names(top->items), QStringList({QStringLiteral("project.txt")}));
        settle();
        FileInfo &remote = fakeAm(account)->currentRemoteState();

        // a new file in the Space's folder, with its upload's progress reported to the extension
        Item fileTemplate;
        fileTemplate.id = QStringLiteral("template-1");
        fileTemplate.parentId = spaceRoot.id;
        fileTemplate.name = QStringLiteral("notes.txt");
        const auto created = create(backend, fileTemplate, sourceFile(QByteArray(12, 'n')), QStringLiteral("upload-1"));
        QVERIFY(waitFor(created));
        QVERIFY2(!created->error, qPrintable(created->error.message));
        QVERIFY(remote.find(QStringLiteral("B/notes.txt")));
        QCOMPARE(created->item.id, QString::fromUtf8(remote.find(QStringLiteral("B/notes.txt"))->fileId));
        QCOMPARE(created->item.parentId, spaceRoot.id);
        QCOMPARE(created->item.size, 12);
        QVERIFY(created->item.caps.testFlag(Capability::AllowsWriting));
        QVERIFY(!host->calls().filter(QStringLiteral("reportTransferProgress(upload-1,")).isEmpty());
        QCOMPARE(itemFor(backend, created->item.id)->item, created->item);

        // a new folder
        Item folderTemplate = fileTemplate;
        folderTemplate.id = QStringLiteral("template-2");
        folderTemplate.name = QStringLiteral("archive");
        folderTemplate.isDir = true;
        const auto newFolder = create(backend, folderTemplate, -1, QStringLiteral("mkcol-1"));
        QVERIFY(waitFor(newFolder));
        QVERIFY2(!newFolder->error, qPrintable(newFolder->error.message));
        QVERIFY(newFolder->item.isDir);
        QVERIFY(remote.find(QStringLiteral("B/archive")));

        // edit, then rename and move into the folder in one call
        const auto edited = modify(backend, created->item, ItemField::Contents, sourceFile(QByteArray(20, 'e')), QStringLiteral("upload-2"));
        QVERIFY(waitFor(edited));
        QVERIFY2(!edited->error, qPrintable(edited->error.message));
        QCOMPARE(edited->item.size, 20);
        QCOMPARE(remote.find(QStringLiteral("B/notes.txt"))->contentChar, 'e');
        Item moved = edited->item;
        moved.name = QStringLiteral("old notes.txt");
        moved.parentId = newFolder->item.id;
        const auto move = modify(backend, moved, ItemField::Filename | ItemField::ParentItemIdentifier, -1, QStringLiteral("move-1"));
        QVERIFY(waitFor(move));
        QVERIFY2(!move->error, qPrintable(move->error.message));
        QCOMPARE(move->item.id, created->item.id);
        QCOMPARE(move->item.parentId, newFolder->item.id);
        QVERIFY(remote.find(QStringLiteral("B/archive/old notes.txt")));
        QVERIFY(!remote.find(QStringLiteral("B/notes.txt")));

        // a move into another Space never reaches a Space
        const Item project = *byName(top->items, QStringLiteral("project.txt"));
        Item elsewhere = project;
        elsewhere.parentId = QStringLiteral("unknown-parent");
        const auto refused = modify(backend, elsewhere, ItemField::ParentItemIdentifier, -1, QStringLiteral("move-2"));
        QVERIFY(waitFor(refused));
        QCOMPARE(refused->error.code, ErrorCode::NoSuchItem);

        // delete the original file
        const auto deleted = remove(backend, project.id, {project.contentVersion, project.metadataVersion});
        QVERIFY(waitFor(deleted));
        QVERIFY2(!deleted->error, qPrintable(deleted->error.message));
        QVERIFY(!remote.find(QStringLiteral("B/project.txt")));
        QCOMPARE(itemFor(backend, project.id)->error.code, ErrorCode::NoSuchItem);

        // the server announces its new etag: the scan finds only what the extension did, and tells nothing
        const auto anchor = currentAnchor(backend);
        QVERIFY(anchor->done);
        const int signalsBefore = host->calls().count(workingSetSignal());
        const int propfindsBefore = server().attempts(QStringLiteral("B"));
        QVERIFY(serveDrives(account, {{QStringLiteral("space-b"), QStringLiteral("Project"), urlB, QStringLiteral("\"2\"")}}));
        QSignalSpy spaceChanged(account->spacesManager(), &GraphApi::SpacesManager::spaceChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_COMPARE(spaceChanged.size(), 1);
        QTRY_VERIFY(server().attempts(QStringLiteral("B")) > propfindsBefore);
        settle();
        const auto changes = changesSince(backend, anchor->anchor);
        QVERIFY(changes->done);
        QVERIFY(!changes->error);
        QVERIFY2(changes->updated.isEmpty(), qPrintable(names(changes->updated).join(QLatin1Char(','))));
        QVERIFY(changes->deleted.isEmpty());
        QCOMPARE(host->calls().count(workingSetSignal()), signalsBefore);
    }

    /** L2 step 6 through DomainController: the server gets clash.txt after the folder was listed, then the extension creates
     * clash.txt. No reply is FilenameCollision (the system would rename the server's file, ruling 6a): the local file goes up
     * under a conflict name, which the reply carries; the server's file keeps its id, name and bytes, and reaches the system
     * through the change feed after the reply.
     */
    void testCreateCollisionEndToEnd()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        const QUrl urlB = spaceUrl(account, QStringLiteral("B"));
        QVERIFY(serveDrives(account, {{QStringLiteral("space-b"), QStringLiteral("Project"), urlB, QStringLiteral("\"1\"")}}));
        fakeAm(account)->setHonourIfMatch(true);
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-b")));
        Folder *folder = addFolder(accountState.get(), urlB, QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        LoopbackFileProviderHost *host = domain.host();
        QTRY_COMPARE(rootListing(backend).size(), 1);
        const Item spaceRoot = rootListing(backend).first();
        const auto top = enumerate(backend, spaceRoot.id);
        QVERIFY(waitFor(top));
        settle();
        FileInfo &remote = fakeAm(account)->currentRemoteState();

        // another user's file, nobody scanned
        remote.insert(QStringLiteral("B/clash.txt"), quint64(10), 's');
        const QByteArray serverFileId = remote.find(QStringLiteral("B/clash.txt"))->fileId;
        const auto anchor = currentAnchor(backend);
        QVERIFY(anchor->done);
        const int signalsBefore = host->calls().count(workingSetSignal());

        Item fileTemplate;
        fileTemplate.id = QStringLiteral("template-clash");
        fileTemplate.parentId = spaceRoot.id;
        fileTemplate.name = QStringLiteral("clash.txt");
        fileTemplate.mtime = 1700000010;
        const auto created = create(backend, fileTemplate, sourceFile(QByteArray(12, 'k')), QStringLiteral("upload-clash"));
        QVERIFY(waitFor(created));
        QVERIFY(created->error.code != ErrorCode::FilenameCollision);
        QVERIFY2(!created->error, qPrintable(created->error.message));
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("clash.txt"), 1700000010);
        QCOMPARE(created->item.name, copyName);
        QCOMPARE(created->item.parentId, spaceRoot.id);
        QVERIFY(!created->shouldFetchContent);
        const FileInfo *copy = remote.find(QStringLiteral("B/") + copyName);
        QVERIFY(copy);
        QCOMPARE(copy->contentChar, 'k');
        QCOMPARE(created->item.id, QString::fromUtf8(copy->fileId));

        // the server's file as it was
        const FileInfo *original = remote.find(QStringLiteral("B/clash.txt"));
        QVERIFY(original);
        QCOMPARE(original->fileId, serverFileId);
        QCOMPARE(original->contentSize, quint64(10));
        QCOMPARE(original->contentChar, 's');

        // after the reply, the system is told of the server's file
        QTRY_VERIFY(host->calls().count(workingSetSignal()) > signalsBefore);
        const auto changes = changesSince(backend, anchor->anchor);
        QVERIFY(changes->done);
        QVERIFY(!changes->error);
        const auto announced = byName(changes->updated, QStringLiteral("clash.txt"));
        QVERIFY2(announced, qPrintable(names(changes->updated).join(QLatin1Char(','))));
        QCOMPARE(announced->id, QString::fromUtf8(serverFileId));
        QCOMPARE(announced->parentId, spaceRoot.id);
        QCOMPARE(announced->size, 10);
    }

    /** A file moved on the server into a folder nobody listed looks deleted to the scan; a local edit of it, arriving after the
     * scan, is not dropped: its bytes reach the server, as the file at its old place or, when something took that name, as a
     * conflict copy next to it. The moved original stays as it was.
     */
    void testEditOfAFileMovedIntoAnUnlistedFolder_data()
    {
        QTest::addColumn<bool>("nameTaken");
        QTest::addRow("old place free") << false;
        QTest::addRow("old place taken") << true;
    }

    void testEditOfAFileMovedIntoAnUnlistedFolder()
    {
        QFETCH(bool, nameTaken);
        FileInfo tree = remoteTree();
        tree.mkdir(QStringLiteral("B/hidden"));
        auto accountState = createDummyAccountWithFileSupport(tree);
        Account *account = accountState->account();
        const QUrl urlB = spaceUrl(account, QStringLiteral("B"));
        QVERIFY(serveDrives(account, {{QStringLiteral("space-b"), QStringLiteral("Project"), urlB, QStringLiteral("\"1\"")}}));
        fakeAm(account)->setHonourIfMatch(true);
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-b")));
        Folder *folder = addFolder(accountState.get(), urlB, QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        QTRY_COMPARE(rootListing(backend).size(), 1);
        const Item spaceRoot = rootListing(backend).first();
        // the Space's folder is listed, "hidden" never is
        const auto top = enumerate(backend, spaceRoot.id);
        QVERIFY(waitFor(top));
        QCOMPARE(names(top->items), QStringList({QStringLiteral("hidden"), QStringLiteral("project.txt")}));
        const Item project = *byName(top->items, QStringLiteral("project.txt"));
        settle();
        FileInfo &remote = fakeAm(account)->currentRemoteState();

        // moved on the server into the unlisted folder (and maybe a new file in its place): the scan sees a deletion
        remote.rename(QStringLiteral("B/project.txt"), QStringLiteral("B/hidden/project.txt"));
        if (nameTaken) {
            remote.insert(QStringLiteral("B/project.txt"), quint64(3), 'X');
        }
        const auto anchor = currentAnchor(backend);
        QVERIFY(anchor->done);
        QVERIFY(serveDrives(account, {{QStringLiteral("space-b"), QStringLiteral("Project"), urlB, QStringLiteral("\"2\"")}}));
        QSignalSpy spaceChanged(account->spacesManager(), &GraphApi::SpacesManager::spaceChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_COMPARE(spaceChanged.size(), 1);
        settle();
        const auto changes = changesSince(backend, anchor->anchor);
        QVERIFY(changes->done);
        QVERIFY(changes->deleted.contains(project.id));
        QCOMPARE(itemFor(backend, project.id)->error.code, ErrorCode::NoSuchItem);

        // the local edit, made before the system heard of the deletion
        const QByteArray edit(11, 'E');
        const int fd = sourceFile(edit);
        QVERIFY(fd >= 0);
        const auto edited = modify(backend, project, ItemField::Contents | ItemField::ContentModificationDate, fd, QStringLiteral("upload-1"));
        QVERIFY(waitFor(edited));
        QVERIFY2(!edited->error, qPrintable(edited->error.message));
        QVERIFY(fcntl(fd, F_GETFD) == -1);
        QVERIFY(edited->item.id != project.id);
        QCOMPARE(edited->item.parentId, spaceRoot.id);
        QCOMPARE(edited->item.name, QStringLiteral("project.txt"));

        // nothing lost: the moved original as it was, the edit's bytes on the server
        const FileInfo *moved = remote.find(QStringLiteral("B/hidden/project.txt"));
        QVERIFY(moved);
        QCOMPARE(QString::fromUtf8(moved->fileId), project.id);
        QCOMPARE(moved->contentChar, 'P');
        QCOMPARE(moved->contentSize, quint64(8));
        const FileInfo *atOldPlace = remote.find(QStringLiteral("B/project.txt"));
        QVERIFY(atOldPlace);
        QCOMPARE(edited->item.id, QString::fromUtf8(atOldPlace->fileId));
        QStringList copies;
        for (const auto &child : std::as_const(remote.find(QStringLiteral("B"))->children)) {
            if (child.name.contains(QStringLiteral("conflicted copy"))) {
                copies.append(child.name);
                QCOMPARE(child.contentChar, 'E');
                QCOMPARE(child.contentSize, quint64(edit.size()));
            }
        }
        if (nameTaken) {
            // the server's file keeps its place and content; the system fetches it, the edit is in the copy
            QCOMPARE(atOldPlace->contentChar, 'X');
            QVERIFY(edited->shouldFetchContent);
            QCOMPARE(copies.size(), 1);
        } else {
            QCOMPARE(atOldPlace->contentChar, 'E');
            QCOMPARE(atOldPlace->contentSize, quint64(edit.size()));
            QVERIFY(copies.isEmpty());
        }
        QCOMPARE(itemFor(backend, edited->item.id)->item.id, edited->item.id);
    }

    /** The edit of a tombstoned file is sent again after its first attempt uploaded it and lost the reply (the system cancelled the
     * transfer while the listing after the PUT was under way): through the controller, the Space and the host, the retry finds the
     * upload at the name and adopts it. No second PUT, no conflict copy, the reply is the first upload's file.
     */
    void testRetriedEditOfAFileMovedIntoAnUnlistedFolderAdoptsItsUpload()
    {
        FileInfo tree = remoteTree();
        tree.mkdir(QStringLiteral("B/hidden"));
        auto accountState = createDummyAccountWithFileSupport(tree);
        Account *account = accountState->account();
        const QUrl urlB = spaceUrl(account, QStringLiteral("B"));
        QVERIFY(serveDrives(account, {{QStringLiteral("space-b"), QStringLiteral("Project"), urlB, QStringLiteral("\"1\"")}}));
        fakeAm(account)->setHonourIfMatch(true);
        Q_EMIT account->credentialsFetched();
        QTRY_VERIFY(account->spacesManager()->space(QStringLiteral("space-b")));
        Folder *folder = addFolder(accountState.get(), urlB, QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        QTRY_COMPARE(rootListing(backend).size(), 1);
        const Item spaceRoot = rootListing(backend).first();
        const auto top = enumerate(backend, spaceRoot.id);
        QVERIFY(waitFor(top));
        const Item project = *byName(top->items, QStringLiteral("project.txt"));
        settle();
        FileInfo &remote = fakeAm(account)->currentRemoteState();

        // moved on the server into the unlisted folder: the scan sees a deletion
        remote.rename(QStringLiteral("B/project.txt"), QStringLiteral("B/hidden/project.txt"));
        QVERIFY(serveDrives(account, {{QStringLiteral("space-b"), QStringLiteral("Project"), urlB, QStringLiteral("\"2\"")}}));
        QSignalSpy spaceChanged(account->spacesManager(), &GraphApi::SpacesManager::spaceChanged);
        Q_EMIT account->credentialsFetched();
        QTRY_COMPARE(spaceChanged.size(), 1);
        settle();
        QCOMPARE(itemFor(backend, project.id)->error.code, ErrorCode::NoSuchItem);

        // the first attempt: the PUT goes through, the listing after it is held and the transfer is cancelled
        Item edited = project;
        // (the same mtime for both attempts: without a server checksum that and the size identify the upload)
        edited.mtime = 1'700'000'123;
        const QByteArray edit(11, 'E');
        const int fd1 = sourceFile(edit);
        QVERIFY(fd1 >= 0);
        server().holdAfterPut(QStringLiteral("B/project.txt"));
        const auto first = modify(backend, edited, ItemField::Contents | ItemField::ContentModificationDate, fd1, QStringLiteral("upload-1"));
        QTRY_COMPARE(server().waiting(), 1);
        const FileInfo *uploaded = remote.find(QStringLiteral("B/project.txt"));
        QVERIFY(uploaded);
        QCOMPARE(uploaded->contentChar, 'E');
        const QString uploadedId = QString::fromUtf8(uploaded->fileId);
        QVERIFY(uploadedId != project.id);
        QCOMPARE(server().puts, 1);
        backend->cancelTransfer(QStringLiteral("upload-1"));
        QVERIFY(waitFor(first));
        QCOMPARE(first->error.code, ErrorCode::Cancelled);
        QVERIFY(fcntl(fd1, F_GETFD) == -1);
        server().releaseAll();

        // the system sends it again: the controller routes it to the Space as before, which adopts the upload
        const int fd2 = sourceFile(edit);
        QVERIFY(fd2 >= 0);
        const auto retried = modify(backend, edited, ItemField::Contents | ItemField::ContentModificationDate, fd2, QStringLiteral("upload-2"));
        QVERIFY(waitFor(retried));
        QVERIFY2(!retried->error, qPrintable(retried->error.message));
        QVERIFY(fcntl(fd2, F_GETFD) == -1);
        QCOMPARE(retried->item.id, uploadedId);
        QCOMPARE(retried->item.parentId, spaceRoot.id);
        QCOMPARE(retried->item.name, QStringLiteral("project.txt"));
        QVERIFY(!retried->shouldFetchContent);
        QCOMPARE(server().puts, 1);
        for (const auto &child : std::as_const(remote.find(QStringLiteral("B"))->children)) {
            QVERIFY2(!child.name.contains(QStringLiteral("conflicted copy")), qPrintable(child.name));
        }
        // the moved original is as it was, and the system can look up what it was given
        const FileInfo *moved = remote.find(QStringLiteral("B/hidden/project.txt"));
        QVERIFY(moved);
        QCOMPARE(QString::fromUtf8(moved->fileId), project.id);
        QCOMPARE(moved->contentChar, 'P');
        QCOMPARE(itemFor(backend, uploadedId)->item.id, uploadedId);
    }

    /// The folder goes while its Space is still starting: the domain and the store go with it, and the start's end changes nothing.
    void testRemovingTheFolderWhileTheSpaceStarts_data()
    {
        QTest::addColumn<bool>("fails");
        QTest::addRow("server answers") << false;
        QTest::addRow("server fails") << true;
    }

    void testRemovingTheFolderWhileTheSpaceStarts()
    {
        QFETCH(bool, fails);
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        QVERIFY(serveDrives(account, {}));
        server().hold(QStringLiteral("B"), fails);
        Folder *folder = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("B")), QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QTRY_COMPARE(server().waiting(), 1);
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        QPointer<QObject> controller = domain.controller;
        QPointer<QObject> host = domain.host();
        BackendService *backend = domain.backend();
        QVERIFY(rootListing(backend).isEmpty());
        QSignalSpy states(controller.data(), SIGNAL(spaceStateChanged(QString, OCC::Vfs::BackendState, QString)));
        QVERIFY(states.isValid());

        // the folder is removed at once: no row is left, the domain is removed and the store deleted
        TestUtils::folderMan()->removeFolderFromGui(folder);
        QCOMPARE(domain.host()->calls().filter(QStringLiteral("removeDomain(")), QStringList({QStringLiteral("removeDomain(PreserveDirtyUserData)")}));
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
        QVERIFY(!QFileInfo::exists(domainRoot(account)));
        const QStringList calls = domain.host()->calls();

        // the held request was aborted with the Space; whatever the server does now is not heard
        server().releaseAll();
        spin(150);
        QVERIFY(host);
        QCOMPARE(domain.host()->calls(), calls);
        QVERIFY(!QFileInfo::exists(itemsDbPath(account)));
        QVERIFY(states.isEmpty());
        processDeferredDeletes();
        QVERIFY(!controller);
        QVERIFY(!host);
    }

    /// A start overtaken by a detach and a new attach: the old start's end (ServerUnreachable from stop()) is not the new Space's failure.
    void testStaleStartDoesNotFailTheNewAttach()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        QVERIFY(serveDrives(account, {}));
        server().hold(QStringLiteral("A"));
        Folder *folder = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("A")), QStringLiteral("space-a"), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        QTRY_COMPARE(server().waiting(), 1);
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        auto *controller = static_cast<DomainController *>(domain.controller.data());
        controller->setStartRetryInterval(std::chrono::milliseconds(20));
        QSignalSpy states(controller, SIGNAL(spaceStateChanged(QString, OCC::Vfs::BackendState, QString)));
        QVERIFY(states.isValid());
        QVERIFY(rootListing(backend).isEmpty());

        // detach and attach again while the first start still waits: the second one is not held
        Vfs &vfs = folder->vfs();
        const VfsSetupParams params = vfs.params();
        QSignalSpy started(&vfs, &Vfs::started);
        vfs.stop();
        vfs.start(params);
        QCOMPARE(started.size(), 1);
        QTRY_COMPARE(rootListing(backend).size(), 1);
        const Item spaceRoot = rootListing(backend).first();
        const auto top = enumerate(backend, spaceRoot.id);
        QVERIFY(waitFor(top));
        QVERIFY(!top->error);
        QVERIFY(byName(top->items, QStringLiteral("readme.txt")));

        // the old request ends: nothing is reported, nothing tried again, the Space is served
        server().releaseAll();
        spin(100);
        const int settled = server().attempts(QStringLiteral("A"));
        spin(150);
        QCOMPARE(server().attempts(QStringLiteral("A")), settled);
        // the new Space's own scans are Busy and Idle; the old start's end is neither Offline nor Error
        for (const auto &state : std::as_const(states)) {
            const auto backendState = state.at(1).value<Vfs::BackendState>();
            QVERIFY2(backendState == Vfs::BackendState::Busy || backendState == Vfs::BackendState::Idle, qPrintable(state.at(2).toString()));
        }
        QCOMPARE(rootListing(backend).size(), 1);
        const auto lookup = itemFor(backend, byName(top->items, QStringLiteral("readme.txt"))->id);
        QVERIFY(waitFor(lookup));
        QVERIFY(!lookup->error);
    }

    /** Quitting the app: the domain is disconnected temporarily and kept, with its store. A Space still starting is stopped.
     *
     * Keep this the last test of the file (see init()).
     */
    void testAppQuit()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        QVERIFY(serveDrives(account, {}));
        Folder *folder = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("A")), QStringLiteral("space-a"), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        QTRY_COMPARE(rootListing(backend).size(), 1);
        // a second Space whose start waits for the server
        settle();
        server().hold(QStringLiteral("B"));
        Folder *starting = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("B")), QStringLiteral("space-b"), QStringLiteral("Project"));
        QVERIFY(starting);
        QTRY_VERIFY(starting->isReady());
        QTRY_COMPARE(server().waiting(), 1);
        QCOMPARE(rootListing(backend).size(), 1);
        QPointer<QObject> host = domain.host();
        domain.host()->clearCalls();

        // as Application::slotCleanup() does first: the folders go (stopping their Vfs), then the quit reaches the plugin
        TestUtils::folderMan()->shutdown();
        QVERIFY(TestUtils::folderMan()->folders().isEmpty());
        _quitEmitted = true;
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        QVERIFY(host);
        QCOMPARE(domain.host()->calls(),
            QStringList({QStringLiteral("disconnectDomain(%1 is not running, temporary)").arg(Theme::instance()->appNameGUI()),
                QStringLiteral("connectBackend(nullptr)")}));
        QVERIFY(!domain.host()->backend());
        // the held start of the second Space ended with the quit: nothing it does afterwards reaches the system
        server().releaseAll();
        spin(100);
        QCOMPARE(domain.host()->calls().size(), 2);
        // a late request is refused, nothing is removed
        const auto anchor = currentAnchor(backend);
        QVERIFY(anchor->done);
        QCOMPARE(anchor->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(QFileInfo::exists(itemsDbPath(account)));
        QVERIFY(QFileInfo(domainRoot(account)).isDir());
        processDeferredDeletes();
        QVERIFY(!domain.controller);
        QVERIFY(!host);
    }
};

QTEST_GUILESS_MAIN(TestFpIntegration)
#include "testfpintegration.moc"
