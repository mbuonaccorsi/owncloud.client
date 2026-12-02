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
#include "domaincontroller.h"
#include "fileproviderhost_loopback.h"
#include "fptypes.h"
#include "spacebackend.h"

#include "accountstate.h"
#include "common/vfs.h"
#include "folderman.h"
#include "libsync/graphapi/spacesmanager.h"
#include "theme.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTemporaryFile>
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

    Folder *addFolder(AccountState *accountState, const QUrl &davUrl, const QString &spaceId, const QString &displayName)
    {
        FolderMan::SyncConnectionDescription description;
        description.davUrl = davUrl;
        description.spaceId = spaceId;
        description.remotePath = QStringLiteral("/");
        description.displayName = displayName;
        description.useVirtualFiles = true;
        description.sortPriority = 0;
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
        // read only until writes land
        QVERIFY(readme.caps.testFlag(Capability::AllowsReading));
        QVERIFY(!readme.caps.testFlag(Capability::AllowsWriting));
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

        // the first: its Space leaves the domain
        folderMan->removeFolderFromGui(personal);
        QVERIFY(!folderMan->folder(account->uuid(), QStringLiteral("space-a")));
        QCOMPARE(names(rootListing(backend)), QStringList({QStringLiteral("Project")}));
        QVERIFY(QFileInfo::exists(itemsDbPath(account)));
        QVERIFY(QFileInfo(domainRoot(account)).isDir());
        QCOMPARE(domain.host()->calls().filter(QStringLiteral("removeDomain(")).size(), 0);

        // the last: the domain is removed, keeping unsynced data, and the store deleted
        folderMan->removeFolderFromGui(project);
        QVERIFY(host);
        const QStringList calls = domain.host()->calls();
        QCOMPARE(calls.filter(QStringLiteral("removeDomain(")), QStringList({QStringLiteral("removeDomain(PreserveDirtyUserData)")}));
        QCOMPARE(calls.last(), QStringLiteral("connectBackend(nullptr)"));
        for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
            QVERIFY2(!QFileInfo::exists(itemsDbPath(account) + suffix), qPrintable(suffix));
        }
        QVERIFY(!QFileInfo::exists(domainRoot(account)));
        processDeferredDeletes();
        QVERIFY(!domain.controller);
        QVERIFY(!host);
    }

    /// Quitting the app: the domain is disconnected temporarily and kept, with its store.
    void testAppQuit()
    {
        auto accountState = createDummyAccountWithFileSupport(remoteTree());
        Account *account = accountState->account();
        Folder *folder = addFolder(accountState.get(), spaceUrl(account, QStringLiteral("A")), QStringLiteral("space-a"), QStringLiteral("Personal"));
        QVERIFY(folder);
        QTRY_VERIFY(folder->isReady());
        const Domain domain = domainOf(folder);
        QVERIFY(domain.controller);
        BackendService *backend = domain.backend();
        QTRY_COMPARE(rootListing(backend).size(), 1);
        QPointer<QObject> host = domain.host();
        domain.host()->clearCalls();

        // as Application::slotCleanup() does first: the folders go (stopping their Vfs), then the quit reaches the plugin
        TestUtils::folderMan()->shutdown();
        QVERIFY(TestUtils::folderMan()->folders().isEmpty());
        QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit"));
        QVERIFY(host);
        QCOMPARE(domain.host()->calls(),
            QStringList({QStringLiteral("disconnectDomain(%1 is not running, temporary)").arg(Theme::instance()->appNameGUI()),
                QStringLiteral("connectBackend(nullptr)")}));
        QVERIFY(!domain.host()->backend());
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
