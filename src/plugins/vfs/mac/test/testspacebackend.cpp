// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "spacebackend.h"

#include "conflictpolicy.h"
#include "fileproviderhost_loopback.h"
#include "itemconversion.h"
#include "itemstore.h"
#include "transfermanager.h"

#include "common/checksums.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QBuffer>
#include <QRandomGenerator>
#include <QtTest>

#include <cerrno>
#include <fcntl.h>
#include <memory>
#include <unistd.h>

using namespace OCC;
using namespace OCC::FileProvider;
using namespace std::chrono_literals;

namespace {

const QString spaceId = QStringLiteral("space-1");
const QString folderName = QStringLiteral("Personal");

FakeAM *fakeAm(Account *account)
{
    return static_cast<FakeAM *>(account->accessManager());
}

bool isClosed(int fd)
{
    return fcntl(fd, F_GETFD) == -1 && errno == EBADF;
}

/// One request the fake server saw.
struct Request
{
    QByteArray verb;
    QString path;
    QByteArray depth;
    // the headers of writes
    QByteArray ifMatch = {};
    QByteArray mtime = {};
    QByteArray checksum = {};
    /// MOVE: the destination, Space-relative
    QString destination = {};
    QByteArray overwrite = {};
};

struct WriteOutcome
{
    int calls = 0;
    Error error;
    Item item;
    quint64 remainingFields = 0;
    bool shouldFetchContent = false;
    bool fdClosedAtCompletion = false;
};

struct ErrorOutcome
{
    int calls = 0;
    Error error;
};

struct ItemOutcome
{
    int calls = 0;
    Error error;
    Item item;
    bool fdClosedAtCompletion = false;
};

struct PageOutcome
{
    int calls = 0;
    Error error;
    QList<Item> items;
    QByteArray nextPage;
};

/// A reply with a fixed status, headers and body.
class ScriptedReply : public FakeReply
{
public:
    ScriptedReply(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent, int status, const QByteArray &body,
        const QList<std::pair<QByteArray, QByteArray>> &headers, std::chrono::milliseconds delay = 0ms)
        : FakeReply(parent)
        , _body(body)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(op);
        open(QIODevice::ReadOnly);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        for (const auto &[name, value] : headers) {
            setRawHeader(name, value);
        }
        QTimer::singleShot(delay, this, [this] {
            Q_EMIT metaDataChanged();
            Q_EMIT downloadProgress(_body.size(), _body.size());
            if (bytesAvailable()) {
                Q_EMIT readyRead();
            }
            checkedFinished();
        });
    }

    qint64 readData(char *buf, qint64 max) override
    {
        max = std::min<qint64>(max, _body.size());
        memcpy(buf, _body.constData(), max);
        _body.remove(0, max);
        return max;
    }
    qint64 bytesAvailable() const override { return _body.size() + QIODevice::bytesAvailable(); }

private:
    QByteArray _body;
};

/// A PROPFIND answered after delay, with the remote state as it was when the request was made.
QNetworkReply *delayedPropfind(FakeAM *am, QNetworkAccessManager::Operation op, const QNetworkRequest &request, std::chrono::milliseconds delay)
{
    // builds the multistatus body now; destroyed before its own (queued) reply would run
    const FakePropfindReply snapshot(am->currentRemoteState(), op, request, nullptr);
    return new ScriptedReply(op, request, am, 207, snapshot.payload, {{"Content-Type", "application/xml; charset=utf-8"}}, delay);
}

QByteArray checksumOf(const QByteArray &data, CheckSums::Algorithm algorithm)
{
    QBuffer buffer;
    buffer.setData(data);
    buffer.open(QIODevice::ReadOnly);
    return ComputeChecksum::computeNow(&buffer, algorithm);
}

/// A Space: a FakeAM account, a real ItemStore in a temp dir, a loopback host and the SpaceBackend under test.
class Space
{
public:
    explicit Space(const FileInfo &remote)
        : _accountState(createDummyAccountWithFileSupport(remote))
        , host(QStringLiteral("domain"), _dir.path(), nullptr)
    {
        _opened = static_cast<bool>(store.open(_dir.filePath(QStringLiteral("items.db"))));
        store.upsertSpace(SpaceRow{spaceId, {}, account()->davUrl(), folderName, {}});
        recordRequests();
        // as a real server: a PUT with a stale If-Match gets 412
        fakeAm(account())->setHonourIfMatch(true);
        backend = std::make_unique<SpaceBackend>(account(), *store.space(spaceId), &store, &host, nullptr);
        QObject::connect(backend.get(), &SpaceService::scanFinished, [this](const Error &error) { scans.append(error); });
        QObject::connect(
            backend.get(), &SpaceService::stateChanged, [this](Vfs::BackendState state, const QString &message) { states.append({state, message}); });
    }

    bool opened() const { return _opened; }
    Account *account() const { return _accountState->account(); }
    FileInfo &remote() { return fakeAm(account())->currentRemoteState(); }
    QString path() const { return _dir.path(); }

    /// Clears and records every request; extra (may be empty) can answer it.
    void recordRequests(const FakeAM::Override &extra = {})
    {
        requests.clear();
        fakeAm(account())->setOverride(
            [this, extra](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *device) -> QNetworkReply * {
                QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
                if (verb.isEmpty() && op == QNetworkAccessManager::GetOperation) {
                    verb = "GET";
                } else if (verb.isEmpty() && op == QNetworkAccessManager::PutOperation) {
                    verb = "PUT";
                } else if (verb.isEmpty() && op == QNetworkAccessManager::DeleteOperation) {
                    verb = "DELETE";
                }
                requests.append({verb, getFilePathFromUrl(request.url()), request.rawHeader("Depth"), request.rawHeader("If-Match"),
                    request.rawHeader("X-OC-Mtime"), request.rawHeader("OC-Checksum"),
                    request.hasRawHeader("Destination") ? getFilePathFromUrl(QUrl::fromEncoded(request.rawHeader("Destination"))) : QString(),
                    request.rawHeader("Overwrite")});
                if (auto *reply = extra ? extra(op, request, device) : nullptr) {
                    return reply;
                }
                // as a real server, a DELETE (also of a folder) with a stale If-Match gets 412 (FakeAM checks PUTs only)
                if (verb == "DELETE" && request.hasRawHeader("If-Match")) {
                    const FileInfo *target = remote().find(getFilePathFromUrl(request.url()));
                    if (target && Utility::normalizeEtag(QString::fromUtf8(request.rawHeader("If-Match"))) != QString::fromUtf8(target->etag)) {
                        return new FakeErrorReply(op, request, fakeAm(account()), 412);
                    }
                }
                return nullptr;
            });
    }

    QString idOf(const QString &path)
    {
        const FileInfo *info = path.isEmpty() ? &remote() : remote().find(path);
        return info ? QString::fromUtf8(info->fileId) : QString();
    }

    std::shared_ptr<ItemOutcome> start()
    {
        auto outcome = std::make_shared<ItemOutcome>();
        backend->start([outcome](const Error &error, const Item &item) {
            ++outcome->calls;
            outcome->error = error;
            outcome->item = item;
        });
        if (!QTest::qWaitFor([&] { return outcome->calls > 0; }, 10s)) {
            qWarning() << "request never completed";
        }
        return outcome;
    }

    std::shared_ptr<ItemOutcome> item(const QString &id)
    {
        auto outcome = std::make_shared<ItemOutcome>();
        backend->itemForIdentifier(id, [outcome](const Error &error, const Item &item) {
            ++outcome->calls;
            outcome->error = error;
            outcome->item = item;
        });
        return outcome;
    }

    /// Starts an enumeration without waiting.
    std::shared_ptr<PageOutcome> requestPage(const QString &containerId, const QByteArray &page = {})
    {
        auto outcome = std::make_shared<PageOutcome>();
        backend->enumerateItems(containerId, page, [outcome](const Error &error, const QList<Item> &items, const QByteArray &nextPage) {
            ++outcome->calls;
            outcome->error = error;
            outcome->items = items;
            outcome->nextPage = nextPage;
        });
        return outcome;
    }

    std::shared_ptr<PageOutcome> enumerate(const QString &containerId, const QByteArray &page = {})
    {
        auto outcome = requestPage(containerId, page);
        if (!QTest::qWaitFor([&] { return outcome->calls > 0; }, 10s)) {
            qWarning() << "request never completed";
        }
        return outcome;
    }

    /// Every page of a container; empty on an error.
    QList<Item> enumerateAll(const QString &containerId)
    {
        QList<Item> items;
        QByteArray page;
        do {
            const auto outcome = enumerate(containerId, page);
            if (outcome->calls != 1 || outcome->error) {
                return {};
            }
            items.append(outcome->items);
            page = outcome->nextPage;
        } while (!page.isEmpty());
        return items;
    }

    /// A fresh write-only file, like the extension's handle. Returns (fd, path).
    std::pair<int, QString> newDestination()
    {
        const QString path = _dir.filePath(QStringLiteral("dest%1").arg(++_fileCounter));
        const int fd = ::open(QFile::encodeName(path).constData(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        return {fd, path};
    }

    /// Starts a fetch without waiting.
    std::shared_ptr<ItemOutcome> requestFetch(const QString &id, int fd, const QString &transferId = QStringLiteral("t1"))
    {
        auto outcome = std::make_shared<ItemOutcome>();
        backend->fetchContents(id, {}, fd, transferId, [outcome, fd](const Error &error, const Item &item) {
            ++outcome->calls;
            outcome->error = error;
            outcome->item = item;
            outcome->fdClosedAtCompletion = isClosed(fd);
        });
        return outcome;
    }

    std::shared_ptr<ItemOutcome> fetch(const QString &id, int fd, const QString &transferId = QStringLiteral("t1"))
    {
        auto outcome = requestFetch(id, fd, transferId);
        if (!QTest::qWaitFor([&] { return outcome->calls > 0; }, 10s)) {
            qWarning() << "request never completed";
        }
        return outcome;
    }

    /// Requests a scan and waits for its scanFinished(); false when none came.
    bool scan()
    {
        const auto before = scans.size();
        backend->requestScan();
        return QTest::qWaitFor([&] { return scans.size() > before; }, 10s);
    }

    int workingSetSignals() const { return host.calls().count(QStringLiteral("signalEnumerator(%1)").arg(workingSetId())); }

    QStringList propfinds() const
    {
        QStringList out;
        for (const auto &request : requests) {
            if (request.verb == "PROPFIND") {
                out.append(request.path + QLatin1Char('@') + QString::fromUtf8(request.depth));
            }
        }
        return out;
    }

    /// A file with these bytes, opened for reading as the extension hands contents over. -1 on failure.
    int newSource(const QByteArray &content)
    {
        const QString path = _dir.filePath(QStringLiteral("source%1").arg(++_fileCounter));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(content) != content.size()) {
            return -1;
        }
        file.close();
        return ::open(QFile::encodeName(path).constData(), O_RDONLY);
    }

    /// A template as the extension sends it for a new item.
    static Item newItem(const QString &parentId, const QString &name, bool isDir = false, qint64 mtime = 0)
    {
        Item item;
        item.id = QStringLiteral("template-") + name;
        item.parentId = parentId;
        item.name = name;
        item.isDir = isDir;
        item.mtime = mtime;
        return item;
    }

    /// The stored item of id as the system has it, and its version.
    Item stored(const QString &id) { return toItem(*store.item(id), true); }
    ItemVersion versionOfStored(const QString &id) { return versionOf(*store.item(id)); }

    std::shared_ptr<WriteOutcome> requestCreate(const Item &itemTemplate, int fd, quint64 options = 0, const QString &transferId = QStringLiteral("w1"))
    {
        auto outcome = std::make_shared<WriteOutcome>();
        const quint64 fields = ItemField::Filename | ItemField::ParentItemIdentifier | ItemField::ContentModificationDate | (fd >= 0 ? ItemField::Contents : 0);
        backend->createItem(itemTemplate, fields, fd, options, transferId, writeCompletion(outcome, fd));
        return outcome;
    }

    std::shared_ptr<WriteOutcome> create(const Item &itemTemplate, int fd, quint64 options = 0, const QString &transferId = QStringLiteral("w1"))
    {
        return waited(requestCreate(itemTemplate, fd, options, transferId));
    }

    std::shared_ptr<WriteOutcome> requestModify(
        const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options = 0, const QString &transferId = QStringLiteral("w2"))
    {
        auto outcome = std::make_shared<WriteOutcome>();
        backend->modifyItem(item, baseVersion, changedFields, fd, options, transferId, writeCompletion(outcome, fd));
        return outcome;
    }

    std::shared_ptr<WriteOutcome> modify(
        const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options = 0, const QString &transferId = QStringLiteral("w2"))
    {
        return waited(requestModify(item, baseVersion, changedFields, fd, options, transferId));
    }

    std::shared_ptr<ErrorOutcome> requestRemove(const QString &id, const ItemVersion &baseVersion, quint64 options = 0)
    {
        auto outcome = std::make_shared<ErrorOutcome>();
        backend->deleteItem(id, baseVersion, options, [outcome](const Error &error) {
            ++outcome->calls;
            outcome->error = error;
        });
        return outcome;
    }

    std::shared_ptr<ErrorOutcome> remove(const QString &id, const ItemVersion &baseVersion, quint64 options = 0)
    {
        auto outcome = requestRemove(id, baseVersion, options);
        if (!QTest::qWaitFor([&] { return outcome->calls > 0; }, 10s)) {
            qWarning() << "request never completed";
        }
        return outcome;
    }

    /// "verb path" of every request but PROPFINDs.
    QStringList writes() const
    {
        QStringList out;
        for (const auto &request : requests) {
            if (request.verb != "PROPFIND") {
                out.append(QString::fromUtf8(request.verb) + QLatin1Char(' ') + request.path);
            }
        }
        return out;
    }

    const Request *lastRequest(const QByteArray &verb) const
    {
        for (auto it = requests.crbegin(); it != requests.crend(); ++it) {
            if (it->verb == verb) {
                return &*it;
            }
        }
        return nullptr;
    }

    /// The invariant: never two live rows with the same (parent, name). Lists the offending "parent/name"s.
    QStringList duplicateNames()
    {
        QSet<QString> seen;
        QStringList duplicates;
        for (const auto &row : store.workingSet({}, -1)) {
            const QString key = row.parentId + QLatin1Char('/') + row.name;
            if (seen.contains(key)) {
                duplicates.append(key);
            }
            seen.insert(key);
        }
        return duplicates;
    }

    /// The live child of parentId named name, if any.
    std::optional<StoredItem> child(const QString &parentId, const QString &name) { return store.childByName(parentId, name); }

    /// Starts the Space and lists the root and A (as Finder would).
    bool startAndListA() { return !start()->error && !enumerateAll(idOf({})).isEmpty() && enumerateAll(idOf(QStringLiteral("A"))).size() == 2; }

    static QByteArray contents(const QString &path)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            return QByteArrayLiteral("<unreadable>");
        }
        return file.readAll();
    }

private:
    static BackendService::WriteCompletion writeCompletion(const std::shared_ptr<WriteOutcome> &outcome, int fd)
    {
        return [outcome, fd](const Error &error, const Item &item, quint64 remainingFields, bool shouldFetchContent) {
            ++outcome->calls;
            outcome->error = error;
            outcome->item = item;
            outcome->remainingFields = remainingFields;
            outcome->shouldFetchContent = shouldFetchContent;
            outcome->fdClosedAtCompletion = fd < 0 || isClosed(fd);
        };
    }

    static std::shared_ptr<WriteOutcome> waited(const std::shared_ptr<WriteOutcome> &outcome)
    {
        if (!QTest::qWaitFor([&] { return outcome->calls > 0; }, 10s)) {
            qWarning() << "request never completed";
        }
        return outcome;
    }

    QTemporaryDir _dir = TestUtils::createTempDir();
    TestUtils::TestUtilsPrivate::AccountStateRaii _accountState;
    bool _opened = false;
    int _fileCounter = 0;

public:
    QList<Request> requests;
    QList<Error> scans;
    QList<std::pair<Vfs::BackendState, QString>> states;
    ItemStore store;
    LoopbackFileProviderHost host;
    std::unique_ptr<SpaceBackend> backend;
};

QStringList namesOf(const QList<Item> &items)
{
    QStringList names;
    for (const auto &item : items) {
        names.append(item.name);
    }
    names.sort();
    return names;
}

}

class TestSpaceBackend : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testStartWritesTheRootRow()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QCOMPARE(space.backend->spaceId(), spaceId);
        QVERIFY(space.backend->writable());

        const auto outcome = space.start();
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@0")}));

        const QString rootId = space.idOf({});
        QCOMPARE(outcome->item.id, rootId);
        QCOMPARE(outcome->item.parentId, rootContainerId());
        QCOMPARE(outcome->item.name, folderName);
        QVERIFY(outcome->item.isDir);
        // a Space root: no rename, move or delete; adding inside as its perms allow
        QCOMPARE(outcome->item.caps,
            FileProvider::Capabilities(Capability::AllowsReading | Capability::AllowsContentEnumerating | Capability::AllowsAddingSubItems));

        const auto root = space.store.item(rootId);
        QVERIFY(root);
        QCOMPARE(root->parentId, rootContainerId());
        QCOMPARE(root->name, folderName);
        QCOMPARE(root->spaceId, spaceId);
        QCOMPARE(root->etag, QString::fromUtf8(space.remote().etag));
        QVERIFY(root->childrenEtag.isNull());
        QCOMPARE(outcome->item, toItem(*root, true));
        QCOMPARE(space.store.space(spaceId)->rootItemId, rootId);
        QCOMPARE(space.store.space(spaceId)->folderName, folderName);
        // DomainController signalled around the attach, not the Space
        QCOMPARE(space.workingSetSignals(), 0);
    }

    void testStartKeepsTheSpaceRowAndReplacesAnOldRoot()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        auto row = *space.store.space(spaceId);
        row.rootItemId = QStringLiteral("old-root");
        row.lastRootEtag = QStringLiteral("scanned");
        QVERIFY(space.store.upsertSpace(row));
        StoredItem oldRoot;
        oldRoot.id = QStringLiteral("old-root");
        oldRoot.spaceId = spaceId;
        oldRoot.parentId = rootContainerId();
        oldRoot.name = folderName;
        oldRoot.isDir = true;
        QVERIFY(space.store.upsert(oldRoot) > 0);
        StoredItem child;
        child.id = QStringLiteral("old-child");
        child.spaceId = spaceId;
        child.parentId = QStringLiteral("old-root");
        child.name = QStringLiteral("x");
        QVERIFY(space.store.upsert(child) > 0);

        const auto outcome = space.start();
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.store.space(spaceId)->rootItemId, space.idOf({}));
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QStringLiteral("scanned"));
        QVERIFY(!space.store.item(QStringLiteral("old-root")));
        QVERIFY(!space.store.item(QStringLiteral("old-child")));
    }

    void testStartFailure()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        fakeAm(space.account())->errorPaths().insert(QString(), 404);
        const auto outcome = space.start();
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::NoSuchItem);
        QVERIFY(!space.store.item(space.idOf({})));
        QVERIFY(space.store.space(spaceId)->rootItemId.isEmpty());
        QTest::qWait(20);
        QCOMPARE(outcome->calls, 1);
    }

    void testItemForIdentifierUsesNoNetwork()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        space.requests.clear();

        const auto outcome = space.item(space.idOf(QStringLiteral("A")));
        QCOMPARE(outcome->calls, 1);
        QVERIFY(!outcome->error);
        QCOMPARE(outcome->item.name, QStringLiteral("A"));
        QCOMPARE(outcome->item.parentId, space.idOf({}));
        QCOMPARE(outcome->item, toItem(*space.store.item(space.idOf(QStringLiteral("A"))), true));

        const auto unknown = space.item(QStringLiteral("unknown"));
        QCOMPARE(unknown->calls, 1);
        QCOMPARE(unknown->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(unknown->error.missingId, QStringLiteral("unknown"));
        QVERIFY(space.requests.isEmpty());
    }

    void testEnumeratePagesFromTheStore()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        space.backend->setPageSize(3);
        space.requests.clear();
        const QString rootId = space.idOf({});

        const auto first = space.enumerate(rootId);
        QCOMPARE(first->calls, 1);
        QVERIFY2(!first->error, qPrintable(first->error.message));
        QCOMPARE(first->items.size(), 3);
        QVERIFY(!first->nextPage.isEmpty());
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@1")}));
        // the listing stored the children: the working set is told once
        QCOMPARE(space.workingSetSignals(), 1);

        QByteArray uuid;
        qint64 startSeq = -1;
        QString lastId;
        QVERIFY(decodePageToken(first->nextPage, &uuid, &startSeq, &lastId));
        QCOMPARE(uuid, space.store.storeUuid().toUtf8());
        QCOMPARE(startSeq, space.store.currentSeq());
        QCOMPARE(lastId, first->items.last().id);

        const auto second = space.enumerate(rootId, first->nextPage);
        QCOMPARE(second->calls, 1);
        QVERIFY(!second->error);
        QCOMPARE(second->items.size(), 1);
        QVERIFY(second->nextPage.isEmpty());
        // later pages: no network
        QCOMPARE(space.requests.size(), 1);
        // nothing changed between the pages: no signal from the last one
        QCOMPARE(space.workingSetSignals(), 1);

        // in id order
        const auto all = first->items + second->items;
        for (qsizetype i = 1; i < all.size(); ++i) {
            QVERIFY(all[i - 1].id < all[i].id);
        }
        QCOMPARE(namesOf(all), QStringList({QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C"), QStringLiteral("S")}));
        for (const auto &item : all) {
            QCOMPARE(item.parentId, rootId);
            // writable, from the perms RDNVCKW
            QCOMPARE(item.caps,
                FileProvider::Capabilities(Capability::AllowsReading | Capability::AllowsContentEnumerating | Capability::AllowsAddingSubItems
                    | Capability::AllowsDeleting | Capability::AllowsRenaming | Capability::AllowsReparenting));
            QCOMPARE(item.size, 0);
        }
        QCOMPARE(space.store.item(rootId)->childrenEtag, QString::fromUtf8(space.remote().etag));
        // the root keeps its name and parent
        QCOMPARE(space.store.item(rootId)->name, folderName);
        QCOMPARE(space.store.item(rootId)->parentId, rootContainerId());
    }

    void testEnumerateASubdirectory()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);

        const auto items = space.enumerateAll(space.idOf(QStringLiteral("A")));
        QCOMPARE(namesOf(items), QStringList({QStringLiteral("a1"), QStringLiteral("a2")}));
        for (const auto &item : items) {
            QCOMPARE(item.parentId, space.idOf(QStringLiteral("A")));
            QVERIFY(!item.isDir);
            QCOMPARE(item.size, 4);
            QCOMPARE(item.caps,
                FileProvider::Capabilities(Capability::AllowsReading | Capability::AllowsEvicting | Capability::AllowsWriting | Capability::AllowsDeleting
                    | Capability::AllowsRenaming | Capability::AllowsReparenting));
            QCOMPARE(item.contentVersion, space.remote().find(QStringLiteral("A/") + item.name)->etag);
        }
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@0"), QStringLiteral("@1"), QStringLiteral("A@1")}));
    }

    void testEnumerateTombstonesChildrenNoLongerListed()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString a1 = space.idOf(QStringLiteral("A/a1"));

        space.remote().remove(QStringLiteral("A/a1"));
        space.remote().insert(QStringLiteral("A/a3"), 2_B);
        const auto items = space.enumerateAll(space.idOf(QStringLiteral("A")));
        QCOMPARE(namesOf(items), QStringList({QStringLiteral("a2"), QStringLiteral("a3")}));
        QVERIFY(!space.store.item(a1));
        QVERIFY(space.store.item(a1, true)->deleted);
        // the change feed has it: the working set is told
        QVERIFY(space.workingSetSignals() > 0);
    }

    void testEnumerateAFileAnswersTheFile()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.requests.clear();

        const auto outcome = space.enumerate(space.idOf(QStringLiteral("A/a1")));
        QVERIFY(!outcome->error);
        QCOMPARE(outcome->items.size(), 1);
        QCOMPARE(outcome->items.first().id, space.idOf(QStringLiteral("A/a1")));
        QVERIFY(outcome->nextPage.isEmpty());
        QVERIFY(space.requests.isEmpty());
    }

    void testEnumerate404RequestsAScan()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const auto scans = space.scans.size();

        space.remote().remove(QStringLiteral("A"));
        const auto outcome = space.enumerate(a);
        QCOMPARE(outcome->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(outcome->error.missingId, a);
        // nothing tombstoned by the listing itself: it may have been a rename
        QVERIFY(space.store.item(a));
        QVERIFY(space.store.item(a1));
        // the scan it requested finds A gone
        QTRY_COMPARE(space.scans.size(), scans + 1);
        QVERIFY(!space.scans.last());
        QVERIFY(!space.store.item(a));
        QVERIFY(!space.store.item(a1));

        // unknown containers
        QCOMPARE(space.enumerate(QStringLiteral("unknown"))->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(space.enumerate(QStringLiteral("unknown"))->error.missingId, QStringLiteral("unknown"));
    }

    void testRenamedDirectoryHitByAnEnumerate404()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/D"));
        remote.insert(QStringLiteral("A/D/d1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A/D"))).size(), 1);
        QVERIFY(space.scan());
        const QString d = space.idOf(QStringLiteral("A/D"));
        const QString d1 = space.idOf(QStringLiteral("A/D/d1"));
        const QByteArray anchor = space.store.currentAnchor();
        const auto scans = space.scans.size();

        // renamed on the server; the extension still enumerates it by its old path
        space.remote().rename(QStringLiteral("A/D"), QStringLiteral("A/E"));
        QCOMPARE(space.enumerate(d)->error.code, ErrorCode::NoSuchItem);
        QTRY_COMPARE(space.scans.size(), scans + 1);
        QVERIFY2(!space.scans.last(), qPrintable(space.scans.last().message));

        // one rename, nothing deleted, and the directory keeps its contents and stays listed
        QCOMPARE(space.store.item(d)->name, QStringLiteral("E"));
        QVERIFY(space.store.item(d1));
        QCOMPARE(space.store.relativePath(d1), QStringLiteral("A/E/d1"));
        QVERIFY(!space.store.item(d)->childrenEtag.isNull());
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(batch.updated.size(), 1);
        QCOMPARE(batch.updated.first().id, d);
        QCOMPARE(namesOf(space.enumerateAll(d)), QStringList({QStringLiteral("d1")}));
    }

    void testDeleteThenReviveRelists()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/D"));
        remote.insert(QStringLiteral("A/D/d1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A/D"))).size(), 1);
        QVERIFY(space.scan());
        const QString d = space.idOf(QStringLiteral("A/D"));
        const QString d1 = space.idOf(QStringLiteral("A/D/d1"));

        // deleted on the server: the scan tombstones D and d1
        const FileInfo saved = *space.remote().find(QStringLiteral("A/D"));
        space.remote().remove(QStringLiteral("A/D"));
        QVERIFY(space.scan());
        QVERIFY(!space.store.item(d));
        QVERIFY(!space.store.item(d1));

        // restored with the same id: revived, unlisted
        space.remote().find(QStringLiteral("A"))->children.insert(QStringLiteral("D"), saved);
        space.remote().findInvalidatingEtags(PathComponents(QStringLiteral("A")));
        QVERIFY(space.scan());
        QVERIFY2(!space.scans.last(), qPrintable(space.scans.last().message));
        QVERIFY(space.store.item(d));
        QVERIFY(space.store.item(d)->childrenEtag.isNull());
        QVERIFY(!space.store.item(d1));

        // so the system enumerates it again, which lists it and brings d1 back
        QCOMPARE(namesOf(space.enumerateAll(d)), QStringList({QStringLiteral("d1")}));
        QVERIFY(space.store.item(d1));
        QVERIFY(!space.store.item(d)->childrenEtag.isNull());

        // and later changes inside it are found by scans again
        space.remote().insert(QStringLiteral("A/D/d2"), 1_B);
        QVERIFY(space.scan());
        QVERIFY(space.store.childByName(d, QStringLiteral("d2")));
    }

    void testEnumerateDuringAScanSurvivesAndQueuesAFollowUp()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("C"))).size(), 2);
        QVERIFY(space.scan());
        const auto scans = space.scans.size();

        space.remote().setContents(QStringLiteral("A/a1"), 10_B);
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        // the scan's listing of C is slow
        bool delayed = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!delayed && getFilePathFromUrl(request.url()) == QStringLiteral("C")) {
                delayed = true;
                return delayedPropfind(fakeAm(space.account()), op, request, 300ms);
            }
            return nullptr;
        });
        space.backend->requestScan();
        QTRY_VERIFY(delayed);

        // meanwhile a remote add under A, and the user opens A
        space.remote().insert(QStringLiteral("A/new"), 3_B);
        QCOMPARE(
            namesOf(space.enumerateAll(space.idOf(QStringLiteral("A")))), QStringList({QStringLiteral("a1"), QStringLiteral("a2"), QStringLiteral("new")}));
        QCOMPARE(space.scans.size(), scans);
        const QString added = space.idOf(QStringLiteral("A/new"));
        QVERIFY(space.store.item(added));

        // the scan commits its older listing of A without deleting the new item, and runs once more
        QTRY_COMPARE(space.scans.size(), scans + 2);
        QVERIFY(!space.scans.at(scans));
        QVERIFY(!space.scans.last());
        QVERIFY(space.store.item(added));
        QCOMPARE(space.store.item(space.idOf(QStringLiteral("C/c1")))->size, 10);
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QString::fromUtf8(space.remote().etag));
        QTest::qWait(50);
        QCOMPARE(space.scans.size(), scans + 2);
    }

    void testEnumerateListingOlderThanTheStoreIsSkipped()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString aId = space.idOf(QStringLiteral("A"));

        // the user's enumeration of A is slow
        bool delayed = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!delayed && getFilePathFromUrl(request.url()) == QStringLiteral("A")) {
                delayed = true;
                return delayedPropfind(fakeAm(space.account()), op, request, 300ms);
            }
            return nullptr;
        });
        const auto page = space.requestPage(aId);
        QTRY_VERIFY(delayed);

        // meanwhile something (a scan's commit) stores a newer view of A
        space.remote().insert(QStringLiteral("A/new"), 3_B);
        StoredItem added;
        added.id = space.idOf(QStringLiteral("A/new"));
        added.spaceId = spaceId;
        added.parentId = aId;
        added.name = QStringLiteral("new");
        added.size = 3;
        added.etag = QString::fromUtf8(space.remote().find(QStringLiteral("A/new"))->etag);
        QVERIFY(space.store.upsert(added) > 0);
        QVERIFY(space.store.setChildrenEtag(aId, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag)));

        // the older listing is not applied (it would delete "new"); the page comes from the store
        QTRY_COMPARE(page->calls, 1);
        QVERIFY2(!page->error, qPrintable(page->error.message));
        QCOMPARE(namesOf(page->items), QStringList({QStringLiteral("a1"), QStringLiteral("a2"), QStringLiteral("new")}));
        QVERIFY(space.store.item(added.id));
        QCOMPARE(space.store.item(aId)->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
    }

    void testEnumeratingAnAncestorOfAChangedDirectoryRequestsAScan()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/S"));
        remote.insert(QStringLiteral("A/S/s1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 1);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A/S"))).size(), 1);
        QVERIFY(space.scan());
        const QString aId = space.idOf(QStringLiteral("A"));
        const QString aChildrenEtag = space.store.item(aId)->childrenEtag;
        const auto scans = space.scans.size();

        // S changes; the user opens A before any scan
        space.remote().setContents(QStringLiteral("A/S/s1"), 9_B);
        QCOMPARE(space.enumerateAll(aId).size(), 1);
        // A still looks changed, and a scan is on its way: it walks A, then S
        QCOMPARE(space.store.item(aId)->childrenEtag, aChildrenEtag);
        QTRY_COMPARE(space.scans.size(), scans + 1);
        QVERIFY2(!space.scans.last(), qPrintable(space.scans.last().message));
        QCOMPARE(space.store.item(space.idOf(QStringLiteral("A/S/s1")))->size, 9);
        QCOMPARE(space.store.item(aId)->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
    }

    void testFetchDuringAScanIsNotOverwritten()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("C"))).size(), 2);
        QVERIFY(space.scan());
        const auto scans = space.scans.size();
        const QString a1 = space.idOf(QStringLiteral("A/a1"));

        space.remote().setContents(QStringLiteral("A/a1"), 10_B);
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        bool delayed = false;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!delayed && getFilePathFromUrl(request.url()) == QStringLiteral("C")) {
                delayed = true;
                return delayedPropfind(fakeAm(space.account()), op, request, 300ms);
            }
            return nullptr;
        });
        space.backend->requestScan();
        QTRY_VERIFY(delayed);

        // after the scan listed A, a1 changes again and the user opens it
        space.remote().setContents(QStringLiteral("A/a1"), 20_B, 'f');
        space.remote().find(QStringLiteral("A/a1"))->checksums = "SHA1:fetched";
        const auto [fd, path] = space.newDestination();
        const auto fetched = space.fetch(a1, fd);
        QVERIFY2(!fetched->error, qPrintable(fetched->error.message));
        QCOMPARE(fetched->item.contentVersion, QByteArray("SHA1:fetched"));
        QCOMPARE(space.scans.size(), scans);

        // the scan's older view of a1 doesn't replace it: no contentVersion flip
        QTRY_COMPARE(space.scans.size(), scans + 2);
        const auto row = space.store.item(a1);
        QCOMPARE(row->size, 20);
        QCOMPARE(row->checksum, QByteArray("SHA1:fetched"));
        QCOMPARE(toItem(*row, true).contentVersion, fetched->item.contentVersion);
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QString::fromUtf8(space.remote().etag));
    }

    void testEnumerateFindsAnotherItemAtThePath()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        const QString a = space.idOf(QStringLiteral("A"));
        space.remote().find(QStringLiteral("A"))->fileId = "replacement";
        const auto scansBefore = space.scans.size();

        const auto outcome = space.enumerate(a);
        QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.store.item(a));
        QVERIFY(!space.store.item(QStringLiteral("replacement")));
        // a scan catches up: A moves out of the store, the replacement comes in
        QTRY_COMPARE(space.scans.size(), scansBefore + 1);
        QVERIFY(!space.store.item(a));
        QVERIFY(space.store.item(QStringLiteral("replacement")));
    }

    void testPageTokenErrors()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        const QString rootId = space.idOf({});
        space.requests.clear();

        for (const QByteArray &token : {QByteArray("garbage"), QByteArray("uuid|x|id"), encodePageToken("foreign-uuid", 0, QStringLiteral("a")),
                 encodePageToken(space.store.storeUuid().toUtf8(), 0, QString())}) {
            const auto outcome = space.enumerate(rootId, token);
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, ErrorCode::PageExpired);
            QVERIFY(outcome->items.isEmpty());
        }
        QVERIFY(space.requests.isEmpty());
    }

    void testTombstoneBetweenPages()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        space.backend->setPageSize(2);
        const QString rootId = space.idOf({});

        const auto first = space.enumerate(rootId);
        QCOMPARE(first->items.size(), 2);
        QVERIFY(!first->nextPage.isEmpty());
        const int signalled = space.workingSetSignals();

        // one of the next page's rows goes away between the pages
        QStringList rest;
        for (const auto &row : space.store.children(rootId, first->items.last().id, -1)) {
            rest.append(row.id);
        }
        QCOMPARE(rest.size(), 2);
        QVERIFY(space.store.tombstone(rest.first()) > 0);

        const auto second = space.enumerate(rootId, first->nextPage);
        QVERIFY(!second->error);
        QCOMPARE(second->items.size(), 1);
        QCOMPARE(second->items.first().id, rest.last());
        QVERIFY(second->nextPage.isEmpty());
        // the last page tells the working set: the change feed reports the deletion
        QCOMPARE(space.workingSetSignals(), signalled + 1);
    }

    void testClashingNamesAreWithheld()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.insert(QStringLiteral("A/X.txt"), 1_B);
        remote.insert(QStringLiteral("A/x.txt"), 2_B);
        remote.insert(QStringLiteral("A/caf\u00e9"), 3_B);
        remote.insert(QStringLiteral("A/cafe\u0301"), 4_B);
        remote.insert(QStringLiteral("A/other"), 5_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 1);

        // the server lists by name: "X.txt" before "x.txt", "cafe\u0301" before "caf\u00e9"
        const auto items = space.enumerateAll(space.idOf(QStringLiteral("A")));
        QCOMPARE(namesOf(items), QStringList({QStringLiteral("X.txt"), QStringLiteral("cafe\u0301"), QStringLiteral("other")}));
        QCOMPARE(space.backend->withheldNames(), QStringList({QStringLiteral("A/caf\u00e9"), QStringLiteral("A/x.txt")}));
        QVERIFY(!space.store.item(space.idOf(QStringLiteral("A/x.txt")), true));

        // the clash resolved on the server: the other one appears, nothing is withheld for it
        space.remote().remove(QStringLiteral("A/X.txt"));
        const auto after = space.enumerateAll(space.idOf(QStringLiteral("A")));
        QCOMPARE(namesOf(after), QStringList({QStringLiteral("cafe\u0301"), QStringLiteral("other"), QStringLiteral("x.txt")}));
        QCOMPARE(space.backend->withheldNames(), QStringList({QStringLiteral("A/caf\u00e9")}));

        space.remote().remove(QStringLiteral("A/caf\u00e9"));
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 3);
        QVERIFY(space.backend->withheldNames().isEmpty());
    }

    void testFetchWritesTheBytesAndKeepsTheRow()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const auto before = *space.store.item(a1);
        const qint64 seq = space.store.currentSeq();
        space.requests.clear();

        const auto [fd, path] = space.newDestination();
        QVERIFY(fd >= 0);
        const auto outcome = space.fetch(a1, fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        const FileInfo *remoteA1 = space.remote().find(QStringLiteral("A/a1"));
        QCOMPARE(Space::contents(path), QByteArray(static_cast<int>(remoteA1->contentSize), remoteA1->contentChar));
        QCOMPARE(outcome->item, toItem(before, true));
        // the etag matched the store's: one GET, no listing, no write
        QCOMPARE(space.requests.size(), 1);
        QCOMPARE(space.requests.first().verb, QByteArray("GET"));
        QCOMPARE(space.store.currentSeq(), seq);
        QTest::qWait(20);
        QCOMPARE(outcome->calls, 1);
    }

    void testFetchOfANewerVersionRefreshesTheRow()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString a1 = space.idOf(QStringLiteral("A/a1"));

        // the server has a newer version, with an oc:checksum; the GET carries a different (transmission) checksum
        space.remote().setContents(QStringLiteral("A/a1"), 6_B, 'n');
        space.remote().find(QStringLiteral("A/a1"))->checksums = "SHA1:listed";
        const QByteArray newEtag = space.remote().find(QStringLiteral("A/a1"))->etag;
        const QByteArray body(6, 'n');
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation) {
                return new ScriptedReply(op, request, fakeAm(space.account()), 200, body,
                    {{"ETag", '"' + newEtag + '"'}, {"Content-Length", QByteArray::number(body.size())},
                        {"OC-Checksum", "MD5:" + checksumOf(body, CheckSums::Algorithm::MD5)}});
            }
            return nullptr;
        });
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        const auto [fd, path] = space.newDestination();
        const auto outcome = space.fetch(a1, fd, QStringLiteral("t7"));
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(Space::contents(path), body);
        QCOMPARE(outcome->item.contentVersion, QByteArray("SHA1:listed"));
        QCOMPARE(outcome->item.size, 6);
        QCOMPARE(outcome->item, toItem(*space.store.item(a1), true));
        // the listing's checksum is stored, never the transmission checksum
        QCOMPARE(space.store.item(a1)->checksum, QByteArray("SHA1:listed"));
        QCOMPARE(space.store.item(a1)->etag, QString::fromUtf8(newEtag));
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("A/a1@0")}));
        QCOMPARE(space.workingSetSignals(), signalled + 1);
        // progress reached the host
        QVERIFY(space.host.calls().contains(QStringLiteral("reportTransferProgress(t7, 6, 6)")));
    }

    void testDownloadThenScanHasNoChangeEvents()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));

        space.remote().setContents(QStringLiteral("A/a1"), 9_B);
        const auto [fd, path] = space.newDestination();
        const auto outcome = space.fetch(a1, fd);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(outcome->item.size, 9);

        const QByteArray anchor = space.store.currentAnchor();
        const int signalled = space.workingSetSignals();
        QVERIFY(space.scan());
        QVERIFY2(!space.scans.last(), qPrintable(space.scans.last().message));
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(!batch.expired);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(space.workingSetSignals(), signalled);
    }

    void testFetch404()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const int signalled = space.workingSetSignals();

        space.remote().remove(QStringLiteral("A/a1"));
        const auto [fd, path] = space.newDestination();
        const auto outcome = space.fetch(a1, fd);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::NoSuchItem);
        // the server's 404 names the item fetched
        QCOMPARE(outcome->error.missingId, a1);
        QVERIFY(outcome->fdClosedAtCompletion);
        QVERIFY(!space.store.item(a1));
        QVERIFY(space.store.item(a1, true)->deleted);
        QCOMPARE(space.workingSetSignals(), signalled + 1);

        // unknown ids and directories: the descriptor is closed too
        const auto [fd2, path2] = space.newDestination();
        const auto unknown = space.fetch(QStringLiteral("unknown"), fd2);
        QCOMPARE(unknown->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(unknown->error.missingId, QStringLiteral("unknown"));
        QVERIFY(isClosed(fd2));
        const auto [fd3, path3] = space.newDestination();
        const auto dir = space.fetch(space.idOf(QStringLiteral("A")), fd3);
        QVERIFY(dir->error);
        QVERIFY(dir->fdClosedAtCompletion);
    }

    void testCancelTransfer()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::GetOperation) {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        const auto [fd, path] = space.newDestination();
        const auto outcome = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd, QStringLiteral("t1"));
        QTRY_COMPARE(space.requests.size(), 1);
        space.backend->cancelTransfer(QStringLiteral("other"));
        QCOMPARE(outcome->calls, 0);
        space.backend->cancelTransfer(QStringLiteral("t1"));
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::Cancelled);
        QVERIFY(outcome->fdClosedAtCompletion);
        QTest::qWait(20);
        QCOMPARE(outcome->calls, 1);
    }

    void testCancelTransferDuringTheFollowUpListing()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.remote().setContents(QStringLiteral("A/a1"), 9_B);
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PROPFIND") {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        const auto [fd, path] = space.newDestination();
        const auto outcome = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd, QStringLiteral("t1"));
        QTRY_COMPARE(space.propfinds().size(), 1);
        QCOMPARE(outcome->calls, 0);
        space.backend->cancelTransfer(QStringLiteral("t1"));
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::Cancelled);
        QVERIFY(outcome->fdClosedAtCompletion);
    }

    // Writes (plan §4.5, §4.7). The fake server honours If-Match (Space's constructor).

    void testWritesWaitForTheStartAndPerformActionIsUnsupported()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.backend->writable());

        // not started: the system retries later
        const int fd = space.newSource("hello");
        const auto create = space.requestCreate(Space::newItem(QStringLiteral("unknown"), QStringLiteral("x")), fd);
        QCOMPARE(create->calls, 1);
        QCOMPARE(create->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(create->fdClosedAtCompletion);
        const int fd2 = space.newSource("hello");
        const auto modify = space.requestModify(Space::newItem(QStringLiteral("unknown"), QStringLiteral("x")), {}, ItemField::Contents, fd2);
        QCOMPARE(modify->calls, 1);
        QCOMPARE(modify->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(modify->fdClosedAtCompletion);
        const auto remove = space.requestRemove(QStringLiteral("unknown"), {});
        QCOMPARE(remove->calls, 1);
        QCOMPARE(remove->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(space.requests.isEmpty());

        QVERIFY(!space.start()->error);
        int calls = 0;
        space.backend->performAction(QStringLiteral("pin"), {space.idOf({})}, [&](const Error &error) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::Unsupported);
        });
        QCOMPARE(calls, 1);
    }

    void testCreateFolder()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        const auto outcome = space.create(Space::newItem(a, QStringLiteral("new"), /*isDir=*/true), -1);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("MKCOL A/new")}));
        // the server's row: a depth-0 listing after the MKCOL (ruling 13)
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("A/new@0")}));
        QVERIFY(space.remote().find(QStringLiteral("A/new")));
        QCOMPARE(outcome->item.id, space.idOf(QStringLiteral("A/new")));
        QCOMPARE(outcome->item.parentId, a);
        QCOMPARE(outcome->item.name, QStringLiteral("new"));
        QVERIFY(outcome->item.isDir);
        QVERIFY(outcome->item.caps.testFlag(Capability::AllowsAddingSubItems));
        QCOMPARE(outcome->remainingFields, quint64(0));
        QVERIFY(!outcome->shouldFetchContent);
        QCOMPARE(outcome->item, space.stored(outcome->item.id));
        // the system knows from the reply
        QCOMPARE(space.workingSetSignals(), signalled);
        QVERIFY(space.duplicateNames().isEmpty());

        // our own write: the next scan finds nothing to tell
        const QByteArray anchor = space.store.currentAnchor();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testCreateFolderThatExists_data()
    {
        QTest::addColumn<bool>("serverHasFolder");
        QTest::addRow("folder: adopted") << true;
        QTest::addRow("file: collision") << false;
    }

    void testCreateFolderThatExists()
    {
        QFETCH(bool, serverHasFolder);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        // created on the server since A was listed
        if (serverHasFolder) {
            space.remote().mkdir(QStringLiteral("A/dup"));
        } else {
            space.remote().insert(QStringLiteral("A/dup"), 3_B);
        }
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "MKCOL") {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 405);
            }
            return nullptr;
        });

        const auto outcome = space.create(Space::newItem(a, QStringLiteral("dup"), /*isDir=*/true), -1);
        QCOMPARE(outcome->calls, 1);
        const QString serverId = space.idOf(QStringLiteral("A/dup"));
        if (serverHasFolder) {
            // two folders merge
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            QCOMPARE(outcome->item.id, serverId);
            QVERIFY(outcome->item.isDir);
        } else {
            QCOMPARE(outcome->error.code, ErrorCode::FilenameCollision);
            QVERIFY(outcome->error.item);
            QCOMPARE(outcome->error.item->id, serverId);
            QVERIFY(!outcome->error.item->isDir);
        }
        // known from now on
        QVERIFY(space.store.item(serverId));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("MKCOL A/dup")}));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testCreateFile()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        const QByteArray content(10, 'N');
        const int fd = space.newSource(content);
        const auto outcome = space.create(Space::newItem(a, QStringLiteral("new.txt"), false, 1700000000), fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        // a look first (a PUT would overwrite), the upload, the server's row
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/new.txt")}));
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("A/new.txt@0"), QStringLiteral("A/new.txt@0")}));
        const Request *put = space.lastRequest("PUT");
        QVERIFY(put);
        // no If-Match on a new file; X-OC-Mtime from the template; OC-Checksum in the account's type
        QVERIFY(put->ifMatch.isEmpty());
        QCOMPARE(put->mtime, QByteArrayLiteral("1700000000"));
        const auto checksum = ChecksumHeader::parseChecksumHeader(put->checksum);
        QVERIFY(checksum.isValid());
        QVERIFY(checksum.type() == space.account()->capabilities().uploadChecksumType());

        const FileInfo *onServer = space.remote().find(QStringLiteral("A/new.txt"));
        QVERIFY(onServer);
        QCOMPARE(onServer->contentSize, quint64(10));
        QCOMPARE(onServer->contentChar, 'N');
        QCOMPARE(outcome->item.id, QString::fromUtf8(onServer->fileId));
        QCOMPARE(outcome->item.parentId, a);
        QCOMPARE(outcome->item.name, QStringLiteral("new.txt"));
        QCOMPARE(outcome->item.size, 10);
        QCOMPARE(outcome->item.mtime, 1700000000);
        QCOMPARE(outcome->item.contentVersion, onServer->etag);
        QVERIFY(outcome->item.caps.testFlag(Capability::AllowsWriting));
        QVERIFY(!outcome->shouldFetchContent);
        QCOMPARE(outcome->remainingFields, quint64(0));
        QCOMPARE(outcome->item, space.stored(outcome->item.id));
        QCOMPARE(space.workingSetSignals(), signalled);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testCreateFileCollision_data()
    {
        QTest::addColumn<QByteArray>("local");
        QTest::addColumn<quint64>("options");
        QTest::addColumn<bool>("serverChecksum");
        // 0: adopted, 1: FilenameCollision, 2: conflict copy
        QTest::addColumn<int>("outcome");
        const quint64 mayExist = CreateOption::MayAlreadyExist;
        QTest::addRow("other content") << QByteArray(4, 'X') << quint64(0) << true << 1;
        QTest::addRow("same content") << QByteArray(4, 'W') << quint64(0) << true << 0;
        QTest::addRow("same size, server without checksum") << QByteArray(4, 'W') << quint64(0) << false << 1;
        QTest::addRow("other size") << QByteArray(5, 'W') << quint64(0) << true << 1;
        // a re-import with contents: local bytes are never taken for the server's unless they are the same
        QTest::addRow("may already exist, other content") << QByteArray(4, 'X') << mayExist << true << 2;
        QTest::addRow("may already exist, other size") << QByteArray(6, 'X') << mayExist << true << 2;
        QTest::addRow("may already exist, server without checksum") << QByteArray(4, 'W') << mayExist << false << 2;
        QTest::addRow("may already exist, same content") << QByteArray(4, 'W') << mayExist << true << 0;
    }

    void testCreateFileCollision()
    {
        QFETCH(QByteArray, local);
        QFETCH(quint64, options);
        QFETCH(bool, serverChecksum);
        QFETCH(int, outcome);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        // A is not listed: its a1 is unknown to the store
        const QString a = space.idOf(QStringLiteral("A"));
        if (serverChecksum) {
            space.remote().find(QStringLiteral("A/a1"))->checksums = QByteArrayLiteral("SHA1:") + checksumOf(QByteArray(4, 'W'), CheckSums::Algorithm::SHA1);
        }
        space.requests.clear();

        const int signalled = space.workingSetSignals();
        const int fd = space.newSource(local);
        const auto result = space.create(Space::newItem(a, QStringLiteral("a1"), false, 1700000003), fd, options);
        QCOMPARE(result->calls, 1);
        QVERIFY(result->fdClosedAtCompletion);
        const QString serverId = space.idOf(QStringLiteral("A/a1"));
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a1"), 1700000003);
        if (outcome == 0) {
            QVERIFY2(!result->error, qPrintable(result->error.message));
            QCOMPARE(result->item.id, serverId);
            QVERIFY(!result->shouldFetchContent);
            QVERIFY(space.writes().isEmpty());
        } else if (outcome == 1) {
            QCOMPARE(result->error.code, ErrorCode::FilenameCollision);
            QVERIFY(result->error.item);
            QCOMPARE(result->error.item->id, serverId);
            QCOMPARE(result->error.item->name, QStringLiteral("a1"));
            QVERIFY(space.writes().isEmpty());
        } else {
            // the local bytes went up as a copy; the server's file is the reply, and the system fetches it
            QVERIFY2(!result->error, qPrintable(result->error.message));
            QCOMPARE(result->item.id, serverId);
            QVERIFY(result->shouldFetchContent);
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/") + copyName}));
            QVERIFY(space.lastRequest("PUT")->ifMatch.isEmpty());
            const FileInfo *copy = space.remote().find(QStringLiteral("A/") + copyName);
            QVERIFY(copy);
            QCOMPARE(copy->contentSize, quint64(local.size()));
            QCOMPARE(copy->contentChar, local.at(0));
            QVERIFY(space.child(a, copyName));
            QCOMPARE(space.workingSetSignals(), signalled + 1);
        }
        // the server's file was not overwritten
        QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'W');
        QVERIFY(space.store.item(serverId));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testCreateWithoutContents()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        space.requests.clear();

        // re-imported without contents, unknown to the server: not matched (no error, no item)
        const auto unmatched = space.create(Space::newItem(a, QStringLiteral("gone.txt")), -1, CreateOption::MayAlreadyExist);
        QCOMPARE(unmatched->calls, 1);
        QVERIFY2(!unmatched->error, qPrintable(unmatched->error.message));
        QVERIFY(unmatched->item.id.isEmpty());
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("A/gone.txt@0")}));
        QVERIFY(space.writes().isEmpty());
        QVERIFY(!space.child(a, QStringLiteral("gone.txt")));

        // re-imported, and the server has it: adopted
        const auto matched = space.create(Space::newItem(a, QStringLiteral("a2")), -1, CreateOption::MayAlreadyExist);
        QVERIFY2(!matched->error, qPrintable(matched->error.message));
        QCOMPARE(matched->item.id, space.idOf(QStringLiteral("A/a2")));

        // a new file without contents is not something the system sends
        const auto empty = space.create(Space::newItem(a, QStringLiteral("empty.txt")), -1);
        QCOMPARE(empty->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.writes().isEmpty());
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testCreateExcludedNames_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<bool>("isDir");
        QTest::addRow("DS_Store") << QStringLiteral(".DS_Store") << false;
        QTest::addRow("Office lock") << QStringLiteral("~$report.docx") << false;
        QTest::addRow("LibreOffice lock") << QStringLiteral(".~lock.report.odt#") << false;
        QTest::addRow("exclude list") << QStringLiteral("file.part") << false;
        QTest::addRow("slash") << QStringLiteral("a/b") << false;
        QTest::addRow("dot dot") << QStringLiteral("..") << true;
        QTest::addRow("empty") << QString() << true;
    }

    void testCreateExcludedNames()
    {
        QFETCH(QString, name);
        QFETCH(bool, isDir);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        space.requests.clear();

        const int fd = isDir ? -1 : space.newSource("data");
        const auto outcome = space.create(Space::newItem(space.idOf(QStringLiteral("A")), name, isDir), fd);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::ExcludedFromSync);
        QVERIFY(outcome->fdClosedAtCompletion);
        // stays local: no server call
        QVERIFY(space.requests.isEmpty());

        // a hidden file in general syncs
        const auto hidden = space.create(Space::newItem(space.idOf(QStringLiteral("A")), QStringLiteral(".gitignore")), space.newSource("x"));
        QVERIFY2(!hidden->error, qPrintable(hidden->error.message));
    }

    void testCreateErrors_data()
    {
        QTest::addColumn<int>("status");
        QTest::addColumn<ErrorCode>("code");
        QTest::addRow("quota") << 507 << ErrorCode::InsufficientQuota;
        QTest::addRow("forbidden") << 403 << ErrorCode::NotPermitted;
        QTest::addRow("unavailable") << 503 << ErrorCode::ServerUnreachable;
        // the parent is still live here: retried after the scan, never deleted by the system
        QTest::addRow("parent gone") << 409 << ErrorCode::CannotSynchronize;
    }

    void testCreateErrors()
    {
        QFETCH(int, status);
        QFETCH(ErrorCode, code);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
            if (op == QNetworkAccessManager::PutOperation || verb == "PUT" || verb == "MKCOL") {
                return new FakeErrorReply(op, request, fakeAm(space.account()), status);
            }
            return nullptr;
        });
        const int scansBefore = space.scans.size();

        const int fd = space.newSource("data");
        const auto file = space.create(Space::newItem(a, QStringLiteral("new.txt")), fd);
        QCOMPARE(file->calls, 1);
        QCOMPARE(file->error.code, code);
        QVERIFY(file->fdClosedAtCompletion);
        const auto folder = space.create(Space::newItem(a, QStringLiteral("dir"), true), -1);
        QCOMPARE(folder->error.code, code);
        if (status == 409) {
            // where the parent went, a scan finds out
            QTRY_VERIFY(space.scans.size() > scansBefore);
        }
        QVERIFY(!space.child(a, QStringLiteral("new.txt")));
        QVERIFY(!space.child(a, QStringLiteral("dir")));

        // an unknown parent: the parent is missing
        const auto orphan = space.create(Space::newItem(QStringLiteral("unknown"), QStringLiteral("x")), space.newSource("x"));
        QCOMPARE(orphan->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(orphan->error.missingId, QStringLiteral("unknown"));
        QVERIFY(orphan->fdClosedAtCompletion);
    }

    void testEdit()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString oldEtag = space.store.item(a1)->etag;
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        Item item = space.stored(a1);
        item.mtime = 1700000001;
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(item, space.versionOfStored(a1), ItemField::Contents | ItemField::ContentModificationDate, fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1")}));
        const Request *put = space.lastRequest("PUT");
        // an edit: If-Match with the stored etag, quoted
        QCOMPARE(put->ifMatch, QByteArray('"' + oldEtag.toUtf8() + '"'));
        QCOMPARE(put->mtime, QByteArrayLiteral("1700000001"));
        QVERIFY(ChecksumHeader::parseChecksumHeader(put->checksum).isValid());

        const FileInfo *onServer = space.remote().find(QStringLiteral("A/a1"));
        QCOMPARE(onServer->contentSize, quint64(6));
        QCOMPARE(onServer->contentChar, 'E');
        QCOMPARE(outcome->item.id, a1);
        QCOMPARE(outcome->item.size, 6);
        QCOMPARE(outcome->item.contentVersion, onServer->etag);
        QVERIFY(!outcome->shouldFetchContent);
        QCOMPARE(outcome->item, space.stored(a1));
        QCOMPARE(space.workingSetSignals(), signalled);

        // the edit is ours: a scan finds nothing to tell
        const QByteArray anchor = space.store.currentAnchor();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(space.workingSetSignals(), signalled);
    }

    void testEditOfARemotelyChangedFileMakesAConflictCopy_data()
    {
        QTest::addColumn<bool>("scannedFirst");
        // the store doesn't know the remote edit: the PUT's If-Match fails (412)
        QTest::addRow("412") << false;
        // the store knows it: the base version tells, without a PUT of the original
        QTest::addRow("base version") << true;
    }

    void testEditOfARemotelyChangedFileMakesAConflictCopy()
    {
        QFETCH(bool, scannedFirst);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const Item base = space.stored(a1);
        const ItemVersion baseVersion = space.versionOfStored(a1);
        space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
        if (scannedFirst) {
            QVERIFY(space.scan());
            QCOMPARE(space.store.item(a1)->size, 7);
        }
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        Item item = base;
        item.mtime = 1700000002;
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(item, baseVersion, ItemField::Contents, fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);

        // the local content went up as a conflict copy, next to it
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a1"), 1700000002);
        const QStringList expectedWrites =
            scannedFirst ? QStringList({QStringLiteral("PUT A/") + copyName}) : QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/") + copyName});
        QCOMPARE(space.writes(), expectedWrites);
        QVERIFY(space.lastRequest("PUT")->ifMatch.isEmpty());
        const FileInfo *copy = space.remote().find(QStringLiteral("A/") + copyName);
        QVERIFY(copy);
        QCOMPARE(copy->contentSize, quint64(6));
        QCOMPARE(copy->contentChar, 'E');
        // the server's version stays and is the reply: the system fetches it
        const FileInfo *original = space.remote().find(QStringLiteral("A/a1"));
        QCOMPARE(original->contentSize, quint64(7));
        QCOMPARE(original->contentChar, 'R');
        QCOMPARE(outcome->item.id, a1);
        QCOMPARE(outcome->item.size, 7);
        QCOMPARE(outcome->item.contentVersion, original->etag);
        QVERIFY(outcome->shouldFetchContent);
        // the copy reaches the system through the working set
        const auto copyRow = space.child(a, copyName);
        QVERIFY(copyRow);
        QCOMPARE(copyRow->id, QString::fromUtf8(copy->fileId));
        QCOMPARE(space.workingSetSignals(), signalled + 1);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testEditConflictWithFailOnConflict()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion baseVersion = space.versionOfStored(a1);
        space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
        space.requests.clear();

        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(space.stored(a1), baseVersion, ItemField::Contents, fd, ModifyOption::FailOnConflict);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::VersionConflict);
        QVERIFY(outcome->fdClosedAtCompletion);
        // no copy: the system resolves it
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1")}));
        QCOMPARE(space.remote().find(QStringLiteral("A"))->children.size(), 2);
        QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'R');
    }

    void testEditConflictWithTheSameContentIsNoConflict()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion baseVersion = space.versionOfStored(a1);
        // the server got this very content meanwhile (e.g. the reply of an earlier attempt was lost)
        space.remote().setContents(QStringLiteral("A/a1"), 6_B, 'E');
        space.remote().find(QStringLiteral("A/a1"))->checksums = QByteArrayLiteral("SHA1:") + checksumOf(QByteArray(6, 'E'), CheckSums::Algorithm::SHA1);
        space.requests.clear();

        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(space.stored(a1), baseVersion, ItemField::Contents, fd, ModifyOption::FailOnConflict);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(!outcome->shouldFetchContent);
        QCOMPARE(outcome->item.id, a1);
        QCOMPARE(outcome->item.size, 6);
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1")}));
        QCOMPARE(space.remote().find(QStringLiteral("A"))->children.size(), 2);
    }

    void testEditOfARemotelyDeletedFile()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.remote().remove(QStringLiteral("A/a1"));
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(space.stored(a1), space.versionOfStored(a1), ItemField::Contents, fd);
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        // If-Match fails on a missing file; the parent is there: the edit comes back as a new file
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/a1")}));
        QVERIFY(space.lastRequest("PUT")->ifMatch.isEmpty());
        const FileInfo *recreated = space.remote().find(QStringLiteral("A/a1"));
        QVERIFY(recreated);
        QCOMPARE(recreated->contentChar, 'E');
        // with its new id, into which the system merges the item
        QCOMPARE(outcome->item.id, QString::fromUtf8(recreated->fileId));
        QVERIFY(outcome->item.id != a1);
        QCOMPARE(outcome->item.parentId, a);
        QCOMPARE(outcome->item.name, QStringLiteral("a1"));
        QVERIFY(!space.store.item(a1));
        QCOMPARE(space.workingSetSignals(), signalled + 1);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testEditInARemotelyDeletedFolder()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.remote().remove(QStringLiteral("A"));
        space.requests.clear();
        const int scansBefore = space.scans.size();

        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(space.stored(a1), space.versionOfStored(a1), ItemField::Contents, fd);
        QCOMPARE(outcome->calls, 1);
        // the parent is live in the store: not NoSuchItem (the system would delete it) but a retry after the scan
        QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1")}));
        QVERIFY(!space.remote().find(QStringLiteral("A")));
        QTRY_VERIFY(space.scans.size() > scansBefore);
        QTRY_VERIFY(!space.store.item(a));
        QVERIFY(!space.store.item(a1));
    }

    void testRenameAndMove()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString b = space.idOf(QStringLiteral("B"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        // a rename: MOVE that never overwrites, then the server's row
        Item renamed = space.stored(a1);
        renamed.name = QStringLiteral("renamed");
        const auto rename = space.modify(renamed, space.versionOfStored(a1), ItemField::Filename, -1);
        QVERIFY2(!rename->error, qPrintable(rename->error.message));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("MOVE A/a1")}));
        const Request *move = space.lastRequest("MOVE");
        QCOMPARE(move->destination, QStringLiteral("A/renamed"));
        QCOMPARE(move->overwrite, QByteArrayLiteral("F"));
        QVERIFY(move->ifMatch.isEmpty());
        QVERIFY(space.remote().find(QStringLiteral("A/renamed")));
        QCOMPARE(rename->item.id, a1);
        QCOMPARE(rename->item.name, QStringLiteral("renamed"));
        QCOMPARE(rename->item.parentId, a);
        QCOMPARE(rename->item, space.stored(a1));

        // a move into another folder
        Item moved = space.stored(a1);
        moved.parentId = b;
        const auto reparent = space.modify(moved, space.versionOfStored(a1), ItemField::ParentItemIdentifier, -1);
        QVERIFY2(!reparent->error, qPrintable(reparent->error.message));
        QCOMPARE(space.lastRequest("MOVE")->destination, QStringLiteral("B/renamed"));
        QVERIFY(space.remote().find(QStringLiteral("B/renamed")));
        QCOMPARE(reparent->item.parentId, b);
        QCOMPARE(*space.store.relativePath(a1), QStringLiteral("B/renamed"));
        QCOMPARE(space.workingSetSignals(), signalled);
        QVERIFY(space.duplicateNames().isEmpty());

        // a folder: its children follow
        Item folder = space.stored(a);
        folder.name = QStringLiteral("A2");
        const auto renameFolder = space.modify(folder, space.versionOfStored(a), ItemField::Filename, -1);
        QVERIFY2(!renameFolder->error, qPrintable(renameFolder->error.message));
        QCOMPARE(*space.store.relativePath(space.idOf(QStringLiteral("A2/a2"))), QStringLiteral("A2/a2"));

        // our own moves: a scan finds nothing to tell
        const QByteArray anchor = space.store.currentAnchor();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testRenameAndEditInOneCall()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.requests.clear();

        Item item = space.stored(a1);
        item.name = QStringLiteral("a1.txt");
        const int fd = space.newSource(QByteArray(9, 'E'));
        const auto outcome = space.modify(item, space.versionOfStored(a1), ItemField::Filename | ItemField::Contents, fd);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        // the move first, then the content to the new place
        QCOMPARE(space.writes(), QStringList({QStringLiteral("MOVE A/a1"), QStringLiteral("PUT A/a1.txt")}));
        QVERIFY(!space.lastRequest("PUT")->ifMatch.isEmpty());
        QVERIFY(!space.remote().find(QStringLiteral("A/a1")));
        QCOMPARE(space.remote().find(QStringLiteral("A/a1.txt"))->contentChar, 'E');
        QCOMPARE(outcome->item.id, a1);
        QCOMPARE(outcome->item.name, QStringLiteral("a1.txt"));
        QCOMPARE(outcome->item.size, 9);
        QVERIFY(!outcome->shouldFetchContent);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testMoveErrors()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString root = space.idOf({});
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        // Overwrite: F as a server does it
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "MOVE" && request.rawHeader("Overwrite") == "F"
                && space.remote().find(getFilePathFromUrl(QUrl::fromEncoded(request.rawHeader("Destination"))))) {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
            }
            return nullptr;
        });

        // onto an existing name: a collision carrying what is there; nothing overwritten
        Item item = space.stored(a1);
        item.name = QStringLiteral("a2");
        const auto collision = space.modify(item, space.versionOfStored(a1), ItemField::Filename, -1);
        QCOMPARE(collision->error.code, ErrorCode::FilenameCollision);
        QVERIFY(collision->error.item);
        QCOMPARE(collision->error.item->id, a2);
        QVERIFY(space.remote().find(QStringLiteral("A/a1")));
        QCOMPARE(space.store.item(a1)->name, QStringLiteral("a1"));

        // a Space's folder stays where it is
        Item rootItem = space.stored(root);
        rootItem.name = QStringLiteral("Other");
        const auto rootRename = space.modify(rootItem, space.versionOfStored(root), ItemField::Filename, -1);
        QCOMPARE(rootRename->error.code, ErrorCode::NotPermitted);

        // into a parent the store doesn't know
        item = space.stored(a1);
        item.parentId = QStringLiteral("unknown");
        const auto unknownParent = space.modify(item, space.versionOfStored(a1), ItemField::ParentItemIdentifier, -1);
        QCOMPARE(unknownParent->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(unknownParent->error.missingId, QStringLiteral("unknown"));

        // the item is neither at its place nor where it was to go: a scan tells deleted from moved; a
        // retry, not NoSuchItem (that only once the store has tombstoned it)
        space.remote().remove(QStringLiteral("A/a1"));
        const int scansBefore = space.scans.size();
        space.requests.clear();
        item = space.stored(a1);
        item.name = QStringLiteral("x");
        const auto gone = space.modify(item, space.versionOfStored(a1), ItemField::Filename, -1);
        QCOMPARE(gone->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.writes().isEmpty());
        QTRY_VERIFY(space.scans.size() > scansBefore);
        QTRY_VERIFY(!space.store.item(a1));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testMetadataOnlyChanges()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.requests.clear();

        // the modification date alone: stored, no server call (no PROPPATCH; it goes with the next upload)
        Item item = space.stored(a1);
        item.mtime = 1600000000;
        const auto mtime = space.modify(item, space.versionOfStored(a1), ItemField::ContentModificationDate, -1);
        QVERIFY2(!mtime->error, qPrintable(mtime->error.message));
        QCOMPARE(mtime->item.mtime, 1600000000);
        QCOMPARE(mtime->remainingFields, quint64(0));
        QCOMPARE(space.store.item(a1)->mtime, 1600000000);

        // the unstored fields: accepted and discarded
        const Item before = space.stored(a1);
        const auto tags = space.modify(before, space.versionOfStored(a1),
            ItemField::TagData | ItemField::ExtendedAttributes | ItemField::LastUsedDate | ItemField::FavoriteRank | ItemField::CreationDate
                | ItemField::FileSystemFlags | ItemField::TypeAndCreator,
            -1);
        QVERIFY2(!tags->error, qPrintable(tags->error.message));
        QCOMPARE(tags->item, before);
        QCOMPARE(tags->remainingFields, quint64(0));
        QVERIFY(space.requests.isEmpty());
    }

    void testDelete()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString etag = space.store.item(a1)->etag;
        space.requests.clear();
        const int signalled = space.workingSetSignals();

        const auto outcome = space.remove(a1, space.versionOfStored(a1));
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE A/a1")}));
        // only what the system had is deleted
        QCOMPARE(space.lastRequest("DELETE")->ifMatch, QByteArray('"' + etag.toUtf8() + '"'));
        QVERIFY(!space.remote().find(QStringLiteral("A/a1")));
        QVERIFY(!space.store.item(a1));
        QVERIFY(space.store.item(a1, true)->deleted);
        QCOMPARE(space.workingSetSignals(), signalled);

        // 404: gone already, which is what was asked
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("A/a2"), 404);
        const auto gone = space.remove(a2, space.versionOfStored(a2));
        QVERIFY2(!gone->error, qPrintable(gone->error.message));
        QVERIFY(!space.store.item(a2));

        // our own deletes: a scan finds nothing to tell
        fakeAm(space.account())->errorPaths().clear();
        space.remote().remove(QStringLiteral("A/a2"));
        const QByteArray anchor = space.store.currentAnchor();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());

        // unknown items and a Space's folder
        QCOMPARE(space.remove(QStringLiteral("unknown"), {})->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(space.remove(space.idOf({}), {})->error.code, ErrorCode::NotPermitted);
    }

    void testDeleteOfARemotelyChangedFileIsRejected_data()
    {
        QTest::addColumn<bool>("scannedFirst");
        // the store has the newer version: no DELETE at all
        QTest::addRow("known") << true;
        // only the server has it: the DELETE's If-Match fails
        QTest::addRow("412") << false;
    }

    void testDeleteOfARemotelyChangedFileIsRejected()
    {
        QFETCH(bool, scannedFirst);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion baseVersion = space.versionOfStored(a1);
        space.remote().setContents(QStringLiteral("A/a1"), 9_B, 'R');
        if (scannedFirst) {
            QVERIFY(space.scan());
        }
        // a server that honours If-Match on DELETE
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::DeleteOperation || request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "DELETE") {
                const FileInfo *target = space.remote().find(getFilePathFromUrl(request.url()));
                if (target && request.hasRawHeader("If-Match")
                    && Utility::normalizeEtag(QString::fromUtf8(request.rawHeader("If-Match"))) != QString::fromUtf8(target->etag)) {
                    return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
                }
            }
            return nullptr;
        });

        const auto outcome = space.remove(a1, baseVersion);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::DeletionRejected);
        // with the server's version, which reappears
        QVERIFY(outcome->error.item);
        QCOMPARE(outcome->error.item->id, a1);
        QCOMPARE(outcome->error.item->size, 9);
        QVERIFY(space.remote().find(QStringLiteral("A/a1")));
        QVERIFY(space.store.item(a1));
        QCOMPARE(space.writes(), scannedFirst ? QStringList() : QStringList({QStringLiteral("DELETE A/a1")}));
    }

    void testDeleteRetriesWhenOnlyMetadataChanged()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        // the etag moved, the content (checksum) didn't
        const QByteArray checksum = QByteArrayLiteral("SHA1:") + checksumOf(QByteArray(4, 'W'), CheckSums::Algorithm::SHA1);
        space.remote().find(QStringLiteral("A/a1"))->checksums = checksum;
        space.remote().find(QStringLiteral("A/a1"), /*invalidateEtags=*/true);
        QVERIFY(space.scan());
        const ItemVersion baseVersion = space.versionOfStored(a1);
        QCOMPARE(baseVersion.contentVersion, checksum);
        int deletes = 0;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::DeleteOperation || request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "DELETE") {
                if (++deletes == 1) {
                    space.remote().find(QStringLiteral("A/a1"))->etag = "metadata-changed";
                    return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
                }
            }
            return nullptr;
        });

        const auto outcome = space.remove(a1, baseVersion);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE A/a1"), QStringLiteral("DELETE A/a1")}));
        QCOMPARE(space.lastRequest("DELETE")->ifMatch, QByteArrayLiteral("\"metadata-changed\""));
        QVERIFY(!space.remote().find(QStringLiteral("A/a1")));
        QVERIFY(!space.store.item(a1));
    }

    void testDeleteFolders()
    {
        FileInfo remote = FileInfo::A12_B12_C12_S12();
        remote.mkdir(QStringLiteral("E"));
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString b = space.idOf(QStringLiteral("B"));
        space.requests.clear();

        // stored children, not recursive: refused at once
        const auto listed = space.remove(a, space.versionOfStored(a));
        QCOMPARE(listed->error.code, ErrorCode::DirectoryNotEmpty);
        QVERIFY(space.requests.isEmpty());

        // never listed: the server tells whether it has children
        const auto unlisted = space.remove(b, space.versionOfStored(b));
        QCOMPARE(unlisted->error.code, ErrorCode::DirectoryNotEmpty);
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("B@1")}));
        QVERIFY(space.writes().isEmpty());
        QVERIFY(space.remote().find(QStringLiteral("B/b1")));

        // empty on the server: deleted, as long as nothing arrives in it meanwhile (If-Match)
        const QString e = space.idOf(QStringLiteral("E"));
        const auto empty = space.remove(e, space.versionOfStored(e));
        QVERIFY2(!empty->error, qPrintable(empty->error.message));
        QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE E")}));
        QVERIFY(!space.lastRequest("DELETE")->ifMatch.isEmpty());
        QVERIFY(!space.store.item(e));

        // recursive: deleted with what is in it
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const auto recursive = space.remove(a, space.versionOfStored(a), DeleteOption::Recursive);
        QVERIFY2(!recursive->error, qPrintable(recursive->error.message));
        QVERIFY(!space.remote().find(QStringLiteral("A")));
        QVERIFY(!space.store.item(a));
        QVERIFY(!space.store.item(a1));
        QVERIFY(space.store.item(a1, true)->deleted);
    }

    // Review round 1

    /// A recursive folder delete checks the folder first: a stale store must not delete someone else's.
    void testRecursiveDeleteChecksTheFolder_data()
    {
        QTest::addColumn<int>("change");
        QTest::addRow("another folder at its path") << 0;
        QTest::addRow("changed inside") << 1;
        QTest::addRow("unchanged") << 2;
    }

    void testRecursiveDeleteChecksTheFolder()
    {
        QFETCH(int, change);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const ItemVersion base = space.versionOfStored(a);
        if (change == 0) {
            space.remote().rename(QStringLiteral("A"), QStringLiteral("A-old"));
            space.remote().mkdir(QStringLiteral("A"));
            space.remote().insert(QStringLiteral("A/theirs"), 3_B);
        } else if (change == 1) {
            space.remote().insert(QStringLiteral("A/new"), 3_B);
        }
        space.requests.clear();
        const int scansBefore = space.scans.size();

        const auto outcome = space.remove(a, base, DeleteOption::Recursive);
        QCOMPARE(outcome->calls, 1);
        // the folder is looked at first (a requested scan may follow)
        QCOMPARE(space.propfinds().value(0), QStringLiteral("A@0"));
        if (change == 2) {
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE A")}));
            QVERIFY(!space.remote().find(QStringLiteral("A")));
            QVERIFY(!space.store.item(a));
            return;
        }
        // nothing deleted; a scan shows what is there now
        QVERIFY(space.writes().isEmpty());
        QVERIFY(space.remote().find(QStringLiteral("A")));
        QVERIFY(space.store.item(a));
        QTRY_VERIFY(space.scans.size() > scansBefore);
        if (change == 0) {
            QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
            QVERIFY(space.remote().find(QStringLiteral("A/theirs")));
        } else {
            QCOMPARE(outcome->error.code, ErrorCode::DeletionRejected);
            QVERIFY(outcome->error.item);
            QCOMPARE(outcome->error.item->id, a);
            QVERIFY(space.remote().find(QStringLiteral("A/new")));
        }
    }

    /// A move checks the item at its place first, and the item at its new place after.
    void testMoveChecksTheItemsIds()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString a2 = space.idOf(QStringLiteral("A/a2"));

        // another file took a1's place (unseen): it is not moved
        space.remote().remove(QStringLiteral("A/a1"));
        space.remote().insert(QStringLiteral("A/a1"), 5_B, 'T');
        const QString theirs = space.idOf(QStringLiteral("A/a1"));
        space.requests.clear();
        int scansBefore = space.scans.size();
        Item item = space.stored(a1);
        item.name = QStringLiteral("renamed");
        const auto stale = space.modify(item, space.versionOfStored(a1), ItemField::Filename, -1);
        QCOMPARE(stale->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.writes().isEmpty());
        QCOMPARE(space.idOf(QStringLiteral("A/a1")), theirs);
        QVERIFY(!space.remote().find(QStringLiteral("A/renamed")));
        QTRY_VERIFY(space.scans.size() > scansBefore);
        QTRY_COMPARE(space.scans.size(), scansBefore + 1);

        // moved, but another item is at the new place afterwards: an error, not success
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "MOVE") {
                auto *reply = new FakeMoveReply(space.remote(), op, request, fakeAm(space.account()));
                space.remote().find(QStringLiteral("A/renamed"))->fileId = "intruder";
                return reply;
            }
            return nullptr;
        });
        scansBefore = space.scans.size();
        item = space.stored(a2);
        item.name = QStringLiteral("renamed");
        const auto replaced = space.modify(item, space.versionOfStored(a2), ItemField::Filename, -1);
        QCOMPARE(replaced->error.code, ErrorCode::CannotSynchronize);
        QCOMPARE(space.writes(), QStringList({QStringLiteral("MOVE A/a2")}));
        // the store doesn't claim the move
        QCOMPARE(space.store.item(a2)->name, QStringLiteral("a2"));
        QTRY_VERIFY(space.scans.size() > scansBefore);
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// A move that already happened (its reply was lost): done, and the content upload follows.
    void testMoveThatAlreadyHappened_data()
    {
        QTest::addColumn<bool>("moveAnswers404");
        // the server has it at the new place before the retry: the check of the source finds nothing
        QTest::addRow("found moved") << false;
        // the MOVE lands but answers 404
        QTest::addRow("MOVE 404") << true;
    }

    void testMoveThatAlreadyHappened()
    {
        QFETCH(bool, moveAnswers404);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        if (moveAnswers404) {
            space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
                if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "MOVE") {
                    delete new FakeMoveReply(space.remote(), op, request, nullptr);
                    return new FakeErrorReply(op, request, fakeAm(space.account()), 404);
                }
                return nullptr;
            });
        } else {
            space.remote().rename(QStringLiteral("A/a1"), QStringLiteral("A/a1.txt"));
            space.requests.clear();
        }

        Item item = space.stored(a1);
        item.name = QStringLiteral("a1.txt");
        const int fd = space.newSource(QByteArray(9, 'E'));
        const auto outcome = space.modify(item, space.versionOfStored(a1), ItemField::Filename | ItemField::Contents, fd);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(outcome->item.id, a1);
        QCOMPARE(outcome->item.name, QStringLiteral("a1.txt"));
        QCOMPARE(outcome->item.size, 9);
        // the content went to the new place
        QCOMPARE(space.writes(),
            moveAnswers404 ? QStringList({QStringLiteral("MOVE A/a1"), QStringLiteral("PUT A/a1.txt")}) : QStringList({QStringLiteral("PUT A/a1.txt")}));
        QCOMPARE(space.remote().find(QStringLiteral("A/a1.txt"))->contentChar, 'E');
        QCOMPARE(space.store.item(a1)->name, QStringLiteral("a1.txt"));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// An edit whose PUT got 404 or 409 looks at the item's path before uploading again: it overwrites nothing.
    void testEditAfterAPut404LooksBeforeUploading_data()
    {
        QTest::addColumn<int>("server");
        // the file is there, unchanged: the edit, conditional on the listed etag
        QTest::addRow("same file, unchanged") << 0;
        // the file is there, edited on the server: a conflict copy
        QTest::addRow("same file, changed") << 1;
        // another file has the name: a conflict copy next to it
        QTest::addRow("another file") << 2;
    }

    void testEditAfterAPut404LooksBeforeUploading()
    {
        QFETCH(int, server);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const ItemVersion base = space.versionOfStored(a1);
        if (server == 1) {
            space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
        } else if (server == 2) {
            space.remote().remove(QStringLiteral("A/a1"));
            space.remote().insert(QStringLiteral("A/a1"), 7_B, 'R');
        }
        const QString atPath = space.idOf(QStringLiteral("A/a1"));
        // the first PUT answers 404 (e.g. a parent renamed and back while it ran)
        int puts = 0;
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::PutOperation && ++puts == 1) {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 404);
            }
            return nullptr;
        });

        Item item = space.stored(a1);
        item.mtime = 1700000004;
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto outcome = space.modify(item, base, ItemField::Contents, fd);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a1"), 1700000004);
        if (server == 0) {
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/a1")}));
            QVERIFY(!space.lastRequest("PUT")->ifMatch.isEmpty());
            QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'E');
            QCOMPARE(outcome->item.id, a1);
            QVERIFY(!outcome->shouldFetchContent);
        } else {
            // the server's file stays
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("PUT A/") + copyName}));
            QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'R');
            QCOMPARE(space.remote().find(QStringLiteral("A/") + copyName)->contentChar, 'E');
            QCOMPARE(outcome->item.id, atPath);
            QVERIFY(outcome->shouldFetchContent);
        }
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// A 409 (or a parent not found where the store has it) names the parent missing only when the store has no live parent.
    void testParentGoneOnlyWhenTheStoreLostIt()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString b = space.idOf(QStringLiteral("B"));
        // the 409 arrives after the store learned the parent is gone (a scan committed meanwhile)
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::PutOperation) {
                space.store.tombstoneSubtree(a);
                return new FakeErrorReply(op, request, fakeAm(space.account()), 409);
            }
            return nullptr;
        });
        const auto file = space.create(Space::newItem(a, QStringLiteral("new.txt")), space.newSource("data"));
        QCOMPARE(file->error.code, ErrorCode::NoSuchItem);
        QCOMPARE(file->error.missingId, a);

        // a MOVE into a parent the server doesn't have (409), still live here: a retry
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "MOVE") {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 409);
            }
            return nullptr;
        });
        const QString b1 = space.idOf(QStringLiteral("B/b1"));
        StoredItem storedB1;
        storedB1.id = b1;
        storedB1.parentId = b;
        storedB1.spaceId = spaceId;
        storedB1.name = QStringLiteral("b1");
        storedB1.etag = QString::fromUtf8(space.remote().find(QStringLiteral("B/b1"))->etag);
        storedB1.perms = QStringLiteral("RDNVW");
        QVERIFY(space.store.upsert(storedB1) > 0);
        QVERIFY(space.store.item(a1, true)->deleted);
        Item moved = space.stored(b1);
        moved.parentId = space.idOf({});
        const auto move = space.modify(moved, space.versionOfStored(b1), ItemField::ParentItemIdentifier, -1);
        QCOMPARE(move->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(move->error.missingId.isEmpty());
    }

    void testContentsWithoutADescriptor()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.requests.clear();
        // a content change without the content: not a success with the old item
        const auto outcome = space.modify(space.stored(a1), space.versionOfStored(a1), ItemField::Contents, -1);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.requests.isEmpty());
    }

    /// A row without etag (e.g. stored from reply headers) makes no edit or delete unconditional: the server is asked first.
    void testEmptyStoredEtag_data()
    {
        QTest::addColumn<bool>("serverChanged");
        QTest::addRow("server unchanged") << false;
        QTest::addRow("server changed") << true;
    }

    void testEmptyStoredEtag()
    {
        QFETCH(bool, serverChanged);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        const ItemVersion base1 = space.versionOfStored(a1);
        const ItemVersion base2 = space.versionOfStored(a2);
        for (const auto &id : {a1, a2}) {
            StoredItem row = *space.store.item(id);
            row.etag.clear();
            QVERIFY(space.store.upsert(row) > 0);
        }
        if (serverChanged) {
            space.remote().setContents(QStringLiteral("A/a1"), 7_B, 'R');
            space.remote().setContents(QStringLiteral("A/a2"), 7_B, 'R');
        }
        space.requests.clear();

        Item item = space.stored(a1);
        item.mtime = 1700000005;
        const int fd = space.newSource(QByteArray(6, 'E'));
        const auto edit = space.modify(item, base1, ItemField::Contents, fd);
        QVERIFY2(!edit->error, qPrintable(edit->error.message));
        QVERIFY(edit->fdClosedAtCompletion);
        const auto remove = space.remove(a2, base2);
        if (!serverChanged) {
            // conditional on the listed etags
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/a1"), QStringLiteral("DELETE A/a2")}));
            QVERIFY(!space.lastRequest("PUT")->ifMatch.isEmpty());
            QVERIFY(!space.lastRequest("DELETE")->ifMatch.isEmpty());
            QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'E');
            QVERIFY2(!remove->error, qPrintable(remove->error.message));
            QVERIFY(!space.remote().find(QStringLiteral("A/a2")));
        } else {
            // a stale base: a conflict copy and a rejected deletion, the server's files stay
            const QString copyName = ConflictPolicy::conflictFileName(QStringLiteral("a1"), 1700000005);
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/") + copyName}));
            QCOMPARE(space.remote().find(QStringLiteral("A/a1"))->contentChar, 'R');
            QVERIFY(edit->shouldFetchContent);
            QCOMPARE(remove->error.code, ErrorCode::DeletionRejected);
            QVERIFY(space.remote().find(QStringLiteral("A/a2")));
        }
        QVERIFY(space.duplicateNames().isEmpty());
    }

    // Review round 2

    /// A recursive delete of a folder whose etag moved: our own writes inside don't block it, anything else does.
    void testRecursiveDeleteAfterWritesInside_data()
    {
        QTest::addColumn<QString>("change");
        QTest::addColumn<bool>("deleted");
        QTest::addRow("own writes only") << QStringLiteral("none") << true;
        QTest::addRow("remote new file") << QStringLiteral("new") << false;
        QTest::addRow("remote edit, one level down") << QStringLiteral("edit") << false;
        QTest::addRow("remote rename") << QStringLiteral("rename") << false;
        QTest::addRow("too many folders") << QStringLiteral("folders") << false;
        QTest::addRow("too many entries") << QStringLiteral("entries") << false;
        QTest::addRow("412 on the DELETE") << QStringLiteral("412") << false;
    }

    void testRecursiveDeleteAfterWritesInside()
    {
        QFETCH(QString, change);
        QFETCH(bool, deleted);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        // a folder made here, and filled here (as a build or a git checkout would)
        const auto folder = space.create(Space::newItem(a, QStringLiteral("D"), true), -1);
        QVERIFY2(!folder->error, qPrintable(folder->error.message));
        const QString d = folder->item.id;
        QVERIFY(!space.create(Space::newItem(d, QStringLiteral("f.txt")), space.newSource("fffff"))->error);
        const auto sub = space.create(Space::newItem(d, QStringLiteral("sub"), true), -1);
        QVERIFY(!sub->error);
        QVERIFY(!space.create(Space::newItem(sub->item.id, QStringLiteral("g.txt")), space.newSource("ggg"))->error);
        // our writes moved the folder's etag on the server, not in the store
        QVERIFY(space.store.item(d)->etag != QString::fromUtf8(space.remote().find(QStringLiteral("A/D"))->etag));

        if (change == QLatin1String("new")) {
            space.remote().insert(QStringLiteral("A/D/theirs"), 3_B);
        } else if (change == QLatin1String("edit")) {
            space.remote().setContents(QStringLiteral("A/D/sub/g.txt"), 9_B, 'R');
        } else if (change == QLatin1String("rename")) {
            space.remote().rename(QStringLiteral("A/D/f.txt"), QStringLiteral("A/D/f2.txt"));
        } else if (change == QLatin1String("folders")) {
            space.backend->setDeleteWalkLimits(1, SpaceBackend::DefaultMaxDeleteWalkEntries);
        } else if (change == QLatin1String("entries")) {
            space.backend->setDeleteWalkLimits(SpaceBackend::DefaultMaxDeleteWalkFolders, 1);
        }
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (change == QLatin1String("412") && op == QNetworkAccessManager::DeleteOperation) {
                return new FakeErrorReply(op, request, fakeAm(space.account()), 412);
            }
            return nullptr;
        });
        const QString folderEtag = QString::fromUtf8(space.remote().find(QStringLiteral("A/D"))->etag);
        const int scansBefore = space.scans.size();

        const auto outcome = space.remove(d, space.versionOfStored(d), DeleteOption::Recursive);
        QCOMPARE(outcome->calls, 1);
        // read only: walked with depth-1 listings
        QVERIFY(space.propfinds().contains(QStringLiteral("A/D@1")));
        if (deleted) {
            QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
            QCOMPARE(space.propfinds().mid(0, 3), QStringList({QStringLiteral("A/D@0"), QStringLiteral("A/D@1"), QStringLiteral("A/D/sub@1")}));
            QCOMPARE(space.writes(), QStringList({QStringLiteral("DELETE A/D")}));
            // conditional on the folder as walked
            QCOMPARE(space.lastRequest("DELETE")->ifMatch, QByteArray('"' + folderEtag.toUtf8() + '"'));
            QVERIFY(!space.remote().find(QStringLiteral("A/D")));
            QVERIFY(!space.store.item(d));
            QVERIFY(!space.store.item(sub->item.id));
            return;
        }
        QCOMPARE(outcome->error.code, ErrorCode::DeletionRejected);
        QVERIFY(outcome->error.item);
        QCOMPARE(outcome->error.item->id, d);
        QCOMPARE(space.writes(), change == QLatin1String("412") ? QStringList({QStringLiteral("DELETE A/D")}) : QStringList());
        QVERIFY(space.remote().find(QStringLiteral("A/D")));
        QVERIFY(space.store.item(d));
        // the user sees what is there now
        QTRY_VERIFY(space.scans.size() > scansBefore);
    }

    /// Leaving Online during the walk ends the delete once; nothing is deleted.
    void testAbortDuringTheDeleteWalk()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const auto folder = space.create(Space::newItem(a, QStringLiteral("D"), true), -1);
        QVERIFY(!folder->error);
        const QString d = folder->item.id;
        const auto sub = space.create(Space::newItem(d, QStringLiteral("sub"), true), -1);
        QVERIFY(!sub->error);
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (getFilePathFromUrl(request.url()) == QStringLiteral("A/D/sub") && request.rawHeader("Depth") == "1") {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        const auto outcome = space.requestRemove(d, space.versionOfStored(d), DeleteOption::Recursive);
        QTRY_VERIFY(space.propfinds().contains(QStringLiteral("A/D/sub@1")));
        QCOMPARE(outcome->calls, 0);
        space.backend->setHostState(Vfs::HostState::Offline);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::ServerUnreachable);
        QTest::qWait(100);
        QCOMPARE(outcome->calls, 1);
        QVERIFY(space.writes().isEmpty());
        QVERIFY(space.remote().find(QStringLiteral("A/D")));
        QVERIFY(space.store.item(d));
    }

    /// A re-import on a server without checksums: equal size and mtime are the same file (classic discovery's rule).
    void testReimportWithoutServerChecksum_data()
    {
        QTest::addColumn<bool>("sameMtime");
        QTest::addRow("same size and mtime: adopted") << true;
        QTest::addRow("other mtime: conflict copy") << false;
    }

    void testReimportWithoutServerChecksum()
    {
        QFETCH(bool, sameMtime);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        const QString a = space.idOf(QStringLiteral("A"));
        const FileInfo *a1 = space.remote().find(QStringLiteral("A/a1"));
        QVERIFY(a1->checksums.isEmpty());
        const qint64 mtime = sameMtime ? a1->lastModifiedInSecondsUTC() : a1->lastModifiedInSecondsUTC() + 60;
        space.requests.clear();

        const int fd = space.newSource(QByteArray(4, 'W'));
        const auto outcome = space.create(Space::newItem(a, QStringLiteral("a1"), false, mtime), fd, CreateOption::MayAlreadyExist);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QVERIFY(outcome->fdClosedAtCompletion);
        QCOMPARE(outcome->item.id, space.idOf(QStringLiteral("A/a1")));
        if (sameMtime) {
            QVERIFY(!outcome->shouldFetchContent);
            QVERIFY(space.writes().isEmpty());
        } else {
            QVERIFY(outcome->shouldFetchContent);
            QCOMPARE(space.writes(), QStringList({QStringLiteral("PUT A/") + ConflictPolicy::conflictFileName(QStringLiteral("a1"), mtime)}));
        }
        QVERIFY(space.duplicateNames().isEmpty());
    }

    void testLeavingOnlineEndsWritesInFlight_data()
    {
        QTest::addColumn<Vfs::HostState>("state");
        QTest::addColumn<ErrorCode>("code");
        QTest::addRow("offline") << Vfs::HostState::Offline << ErrorCode::ServerUnreachable;
        QTest::addRow("paused") << Vfs::HostState::Paused << ErrorCode::ServerUnreachable;
        QTest::addRow("signed out") << Vfs::HostState::SignedOut << ErrorCode::NotAuthenticated;
    }

    void testLeavingOnlineEndsWritesInFlight()
    {
        QFETCH(Vfs::HostState, state);
        QFETCH(ErrorCode, code);
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        // every write hangs, and a listing
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
            if (verb != "PROPFIND" || getFilePathFromUrl(request.url()) == QStringLiteral("B")) {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        const int fd1 = space.newSource("upload");
        const auto upload = space.requestCreate(Space::newItem(a, QStringLiteral("new.txt")), fd1);
        const auto mkcol = space.requestCreate(Space::newItem(a, QStringLiteral("dir"), true), -1);
        Item renamed = space.stored(a1);
        renamed.name = QStringLiteral("renamed");
        const auto move = space.requestModify(renamed, space.versionOfStored(a1), ItemField::Filename, -1);
        const auto remove = space.requestRemove(a2, space.versionOfStored(a2));
        const auto listing = space.requestPage(space.idOf(QStringLiteral("B")));
        QTRY_COMPARE(space.writes().size(), 4);
        QCOMPARE(space.propfinds().filter(QStringLiteral("B@1")).size(), 1);
        for (const auto &outcome : {upload, mkcol, move}) {
            QCOMPARE(outcome->calls, 0);
        }

        space.backend->setHostState(state);
        for (const auto &outcome : {upload, mkcol, move}) {
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, code);
            QVERIFY(outcome->fdClosedAtCompletion);
        }
        QCOMPARE(remove->calls, 1);
        QCOMPARE(remove->error.code, code);
        QCOMPARE(listing->calls, 1);
        QCOMPARE(listing->error.code, code);
        // and nothing more afterwards
        QTest::qWait(50);
        for (const auto &outcome : {upload, mkcol, move}) {
            QCOMPARE(outcome->calls, 1);
        }
        QCOMPARE(remove->calls, 1);
        QCOMPARE(space.store.item(a1)->name, QStringLiteral("a1"));
        QVERIFY(space.store.item(a2));
    }

    void testStopAndCancelEndWritesInFlight()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() != "PROPFIND") {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        // cancelling the transfer of a create (its PUT) and of a modify (its MOVE)
        const int fd1 = space.newSource("upload");
        const auto upload = space.requestCreate(Space::newItem(a, QStringLiteral("new.txt")), fd1, 0, QStringLiteral("t-upload"));
        Item renamed = space.stored(a1);
        renamed.name = QStringLiteral("renamed");
        const auto move = space.requestModify(renamed, space.versionOfStored(a1), ItemField::Filename, -1, 0, QStringLiteral("t-move"));
        QTRY_COMPARE(space.writes().size(), 2);
        space.backend->cancelTransfer(QStringLiteral("other"));
        QCOMPARE(upload->calls, 0);
        space.backend->cancelTransfer(QStringLiteral("t-upload"));
        QCOMPARE(upload->calls, 1);
        QCOMPARE(upload->error.code, ErrorCode::Cancelled);
        QVERIFY(upload->fdClosedAtCompletion);
        QCOMPARE(move->calls, 0);
        space.backend->cancelTransfer(QStringLiteral("t-move"));
        QCOMPARE(move->calls, 1);
        QCOMPARE(move->error.code, ErrorCode::Cancelled);

        // stop() answers the rest once
        const int fd2 = space.newSource("upload");
        const auto pendingUpload = space.requestCreate(Space::newItem(a, QStringLiteral("other.txt")), fd2);
        const auto pendingMkcol = space.requestCreate(Space::newItem(a, QStringLiteral("dir"), true), -1);
        const auto pendingDelete = space.requestRemove(a1, space.versionOfStored(a1));
        QTRY_COMPARE(space.writes().size(), 5);
        space.backend->stop();
        for (const auto &outcome : {pendingUpload, pendingMkcol}) {
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, ErrorCode::ServerUnreachable);
            QVERIFY(outcome->fdClosedAtCompletion);
        }
        QCOMPARE(pendingDelete->calls, 1);
        QCOMPARE(pendingDelete->error.code, ErrorCode::ServerUnreachable);
        space.backend.reset();
        QCOMPARE(pendingUpload->calls, 1);
        QCOMPARE(pendingDelete->calls, 1);
    }

    /// Writes followed by a scan: our own changes come back as nothing (plan §4.5, last paragraph).
    void testWritesThenScanHaveNoChangeEvents()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("B"))).size(), 2);
        QVERIFY(space.scan());
        const QString a = space.idOf(QStringLiteral("A"));
        const QString b = space.idOf(QStringLiteral("B"));

        QVERIFY(!space.create(Space::newItem(a, QStringLiteral("dir"), true), -1)->error);
        QVERIFY(!space.create(Space::newItem(a, QStringLiteral("f.txt")), space.newSource("ffff"))->error);
        const QString a1 = space.idOf(QStringLiteral("A/a1"));
        QVERIFY(!space.modify(space.stored(a1), space.versionOfStored(a1), ItemField::Contents, space.newSource("edited"))->error);
        Item moved = space.stored(a1);
        moved.parentId = b;
        QVERIFY(!space.modify(moved, space.versionOfStored(a1), ItemField::ParentItemIdentifier, -1)->error);
        const QString b1 = space.idOf(QStringLiteral("B/b1"));
        QVERIFY(!space.remove(b1, space.versionOfStored(b1))->error);
        QVERIFY(space.duplicateNames().isEmpty());

        const QByteArray anchor = space.store.currentAnchor();
        const int signalled = space.workingSetSignals();
        QVERIFY(space.scan());
        QVERIFY2(!space.scans.last(), qPrintable(space.scans.last().message));
        const auto batch = space.store.changesSince(anchor, 100);
        QVERIFY(!batch.expired);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(space.workingSetSignals(), signalled);
        // and the store is the server's
        QCOMPARE(*space.store.relativePath(a1), QStringLiteral("B/a1"));
        QVERIFY(!space.store.item(b1));
        QVERIFY(space.child(a, QStringLiteral("f.txt")));
        QVERIFY(space.duplicateNames().isEmpty());
    }

    /// An enumeration of a folder in flight while a write lands in it: the listing doesn't undo the write.
    void testListingInFlightKeepsAWrite()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.startAndListA());
        const QString a = space.idOf(QStringLiteral("A"));
        // the listing of A answers late, with the server as it was before the create
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PROPFIND" && request.rawHeader("Depth") == "1"
                && getFilePathFromUrl(request.url()) == QStringLiteral("A")) {
                return delayedPropfind(fakeAm(space.account()), op, request, 300ms);
            }
            return nullptr;
        });
        const auto listing = space.requestPage(a);
        QTRY_COMPARE(space.propfinds().size(), 1);
        const auto created = space.create(Space::newItem(a, QStringLiteral("new.txt")), space.newSource("new"));
        QVERIFY2(!created->error, qPrintable(created->error.message));
        QTRY_COMPARE(listing->calls, 1);
        QVERIFY(!listing->error);
        // still there, and listed
        QVERIFY(space.store.item(created->item.id));
        QVERIFY(namesOf(listing->items).contains(QStringLiteral("new.txt")));
    }

    void testStopAnswersEveryPendingRequestOnce()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.remote().setContents(QStringLiteral("A/a2"), 9_B);
        // the listing of A, the GET of a1 and the follow-up listing of a2 hang
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const QString path = getFilePathFromUrl(request.url());
            if (path == QStringLiteral("A") || path == QStringLiteral("A/a1")
                || (path == QStringLiteral("A/a2") && op != QNetworkAccessManager::GetOperation)) {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });
        // a scan in flight too: the root listing hangs as well
        space.remote().insert(QStringLiteral("new"), 1_B);

        const auto listing = space.requestPage(space.idOf(QStringLiteral("A")));
        const auto [fd1, path1] = space.newDestination();
        const auto download = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd1, QStringLiteral("t1"));
        const auto [fd2, path2] = space.newDestination();
        const auto followUp = space.requestFetch(space.idOf(QStringLiteral("A/a2")), fd2, QStringLiteral("t2"));
        QTRY_COMPARE(space.requests.size(), 4);
        QCOMPARE(listing->calls, 0);
        QCOMPARE(download->calls, 0);
        QCOMPARE(followUp->calls, 0);
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(space.account()));
        });
        space.backend->requestScan();
        QTRY_COMPARE(space.requests.size(), 1);
        const auto scans = space.scans.size();
        const auto states = space.states.size();
        const auto calls = space.host.calls().size();

        space.backend->stop();
        for (const auto &outcome : {listing}) {
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, ErrorCode::ServerUnreachable);
        }
        for (const auto &outcome : {download, followUp}) {
            QCOMPARE(outcome->calls, 1);
            QCOMPARE(outcome->error.code, ErrorCode::ServerUnreachable);
            QVERIFY(outcome->fdClosedAtCompletion);
        }

        // idempotent; nothing more afterwards
        space.backend->stop();
        space.backend->requestScan();
        QTest::qWait(100);
        QCOMPARE(listing->calls, 1);
        QCOMPARE(download->calls, 1);
        QCOMPARE(followUp->calls, 1);
        QCOMPARE(space.scans.size(), scans);
        QCOMPARE(space.states.size(), states);
        QCOMPARE(space.host.calls().size(), calls);
        QCOMPARE(space.requests.size(), 1);

        // new requests after stop fail at once
        const auto late = space.item(space.idOf({}));
        QCOMPARE(late->calls, 1);
        QCOMPARE(late->error.code, ErrorCode::ServerUnreachable);
        const auto [fd3, path3] = space.newDestination();
        const auto lateFetch = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd3);
        QCOMPARE(lateFetch->calls, 1);
        QCOMPARE(lateFetch->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(lateFetch->fdClosedAtCompletion);

        space.backend.reset();
        QCOMPARE(listing->calls, 1);
    }

    void testDestructionAnswersPendingRequests()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(space.account()));
        });
        auto outcome = std::make_shared<ItemOutcome>();
        space.backend->start([outcome](const Error &error, const Item &) {
            ++outcome->calls;
            outcome->error = error;
        });
        QTRY_COMPARE(space.requests.size(), 1);
        space.backend.reset();
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::ServerUnreachable);
    }

    void testScanSignalsAndStates()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        // the first scan records last_root_etag
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QString::fromUtf8(space.remote().etag));
        space.states.clear();
        int signalled = space.workingSetSignals();

        // a remote change: Busy, then Idle; the working set is told
        space.remote().insert(QStringLiteral("new"), 1_B);
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QCOMPARE(space.states.size(), 2);
        QCOMPARE(space.states.at(0).first, Vfs::BackendState::Busy);
        QCOMPARE(space.states.at(1).first, Vfs::BackendState::Idle);
        QCOMPARE(space.workingSetSignals(), signalled + 1);
        QVERIFY(space.store.childByName(space.idOf({}), QStringLiteral("new")));

        // unchanged: one PROPFIND, no state change, no signal
        space.requests.clear();
        signalled = space.workingSetSignals();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@1")}));
        QCOMPARE(space.states.size(), 2);
        QCOMPARE(space.workingSetSignals(), signalled);

        // unreachable: Offline with a message; last_root_etag kept
        const QString lastRootEtag = space.store.space(spaceId)->lastRootEtag;
        space.remote().insert(QStringLiteral("newer"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::ServerUnreachable);
        QCOMPARE(space.states.last().first, Vfs::BackendState::Offline);
        QVERIFY(!space.states.last().second.isEmpty());
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, lastRootEtag);

        // 401: scanFinished(NotAuthenticated), Offline as for a failed start (DomainController), not Error
        fakeAm(space.account())->errorPaths().insert(QString(), 401);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::NotAuthenticated);
        QCOMPARE(space.states.last().first, Vfs::BackendState::Offline);

        // recovered
        fakeAm(space.account())->errorPaths().clear();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QCOMPARE(space.states.last().first, Vfs::BackendState::Idle);
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QString::fromUtf8(space.remote().etag));
    }

    void testFailedPassIsRetriedWithBackoff()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("C"))).size(), 2);
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QVERIFY(!space.backend->isRetryScheduled());
        space.backend->setRetryBackoff(50ms, 200ms);

        QElapsedTimer clock;
        clock.start();
        QList<qint64> finishedAt;
        QObject::connect(space.backend.get(), &SpaceService::scanFinished, [&] { finishedAt.append(clock.elapsed()); });

        // a quiet Space: one change trigger, and the changed folder answers 503 for a while
        const QString a2 = space.idOf(QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().setContents(QStringLiteral("C/c1"), 7_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 503);
        space.backend->requestScan();

        // retried without any further trigger, with growing delays: 50, 100, 200, 200 ms
        QTRY_VERIFY_WITH_TIMEOUT(finishedAt.size() >= 5, 10000);
        for (qsizetype i = 0; i < finishedAt.size(); ++i) {
            QCOMPARE(space.scans.at(space.scans.size() - finishedAt.size() + i).code, ErrorCode::ServerUnreachable);
        }
        const QList<qint64> minimumGaps{45, 90, 180, 180};
        for (qsizetype i = 0; i < minimumGaps.size(); ++i) {
            QVERIFY2(finishedAt.at(i + 1) - finishedAt.at(i) >= minimumGaps.at(i), qPrintable(QString::number(finishedAt.at(i + 1) - finishedAt.at(i))));
        }
        // the retries reach the escalation: the deletion elsewhere is delivered
        QVERIFY(!space.store.item(a2));
        QVERIFY(space.backend->isRetryScheduled());

        // recovered: the next retry completes, and nothing more is scheduled
        fakeAm(space.account())->errorPaths().clear();
        QTRY_VERIFY_WITH_TIMEOUT(!space.scans.last(), 5000);
        QCOMPARE(space.store.item(space.idOf(QStringLiteral("C/c1")))->size, 7);
        QCOMPARE(space.store.space(spaceId)->lastRootEtag, QString::fromUtf8(space.remote().etag));
        QVERIFY(!space.backend->isRetryScheduled());
        const auto scans = space.scans.size();
        QTest::qWait(400);
        QCOMPARE(space.scans.size(), scans);
    }

    void testRetryCoalescesAndStopCancelsIt()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        space.backend->setRetryBackoff(10s, 10s);

        space.remote().insert(QStringLiteral("new"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::ServerUnreachable);
        QVERIFY(space.backend->isRetryScheduled());

        // a real trigger runs at once, not after the backoff; its failure schedules the next retry
        QElapsedTimer clock;
        clock.start();
        QVERIFY(space.scan());
        QVERIFY(clock.elapsed() < 5000);
        QVERIFY(space.backend->isRetryScheduled());

        // ... and its success cancels it
        fakeAm(space.account())->errorPaths().clear();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QVERIFY(!space.backend->isRetryScheduled());

        // stop() cancels a scheduled retry
        space.remote().insert(QStringLiteral("newer"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QVERIFY(space.backend->isRetryScheduled());
        space.backend->stop();
        QVERIFY(!space.backend->isRetryScheduled());
    }

    void testNotAuthenticatedIsNotRetried()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        space.backend->setRetryBackoff(20ms, 20ms);
        fakeAm(space.account())->errorPaths().insert(QString(), 401);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::NotAuthenticated);
        QVERIFY(!space.backend->isRetryScheduled());
        const auto scans = space.scans.size();
        QTest::qWait(100);
        QCOMPARE(space.scans.size(), scans);
    }

    void testQueuedFollowUpScanRunsOnce()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        space.requests.clear();

        space.backend->requestScan();
        space.backend->requestScan();
        space.backend->requestScan();
        space.backend->requestScan();
        QTRY_COMPARE(space.scans.size(), 2);
        QTest::qWait(100);
        QCOMPARE(space.scans.size(), 2);
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@1"), QStringLiteral("@1")}));
    }

    void testScanWaitsForStart()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        space.backend->requestScan();
        QTest::qWait(50);
        QVERIFY(space.requests.isEmpty());
        QVERIFY(!space.start()->error);
        QTRY_COMPARE(space.scans.size(), 1);
        QVERIFY(!space.scans.last());
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@0"), QStringLiteral("@1")}));
    }

    void testHostState()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.requests.clear();

        for (const auto [state, code] : {std::pair{Vfs::HostState::Offline, ErrorCode::ServerUnreachable},
                 std::pair{Vfs::HostState::Paused, ErrorCode::ServerUnreachable}, std::pair{Vfs::HostState::SignedOut, ErrorCode::NotAuthenticated}}) {
            space.backend->setHostState(state);
            QCOMPARE(space.item(space.idOf(QStringLiteral("A")))->error.code, code);
            const auto page = space.requestPage(space.idOf(QStringLiteral("A")));
            QCOMPARE(page->calls, 1);
            QCOMPARE(page->error.code, code);
            const auto [fd, path] = space.newDestination();
            const auto fetch = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd);
            QCOMPARE(fetch->calls, 1);
            QCOMPARE(fetch->error.code, code);
            QVERIFY(fetch->fdClosedAtCompletion);
            // scans wait
            space.backend->requestScan();
        }
        QTest::qWait(50);
        QVERIFY(space.requests.isEmpty());
        QVERIFY(space.scans.isEmpty());

        // back online: the queued scan runs, once
        space.backend->setHostState(Vfs::HostState::Online);
        QTRY_COMPARE(space.scans.size(), 1);
        QTest::qWait(50);
        QCOMPARE(space.scans.size(), 1);
        QVERIFY(!space.item(space.idOf(QStringLiteral("A")))->error);
    }

    void testSignOutEndsRunningTransfers()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(space.account()));
        });
        const auto [fd, path] = space.newDestination();
        const auto outcome = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd);
        QTRY_COMPARE(space.requests.size(), 1);
        space.backend->setHostState(Vfs::HostState::SignedOut);
        QCOMPARE(outcome->calls, 1);
        QCOMPARE(outcome->error.code, ErrorCode::NotAuthenticated);
        QVERIFY(outcome->fdClosedAtCompletion);
    }

    void testStopWithARetryPendingAnswersEveryRequestOnce()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.backend->setRetryBackoff(10s, 10s);

        // a failed pass: the retry is scheduled
        space.remote().insert(QStringLiteral("new"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::ServerUnreachable);
        QVERIFY(space.backend->isRetryScheduled());

        // requests waiting for the network meanwhile
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const QString path = getFilePathFromUrl(request.url());
            if (path == QStringLiteral("A") || path == QStringLiteral("A/a1")) {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });
        const auto listing = space.requestPage(space.idOf(QStringLiteral("A")));
        const auto [fd, path] = space.newDestination();
        const auto download = space.requestFetch(space.idOf(QStringLiteral("A/a1")), fd);
        QTRY_COMPARE(space.requests.size(), 2);
        const auto scans = space.scans.size();
        const auto states = space.states.size();
        const auto calls = space.host.calls().size();

        space.backend->stop();
        QCOMPARE(listing->calls, 1);
        QCOMPARE(listing->error.code, ErrorCode::ServerUnreachable);
        QCOMPARE(download->calls, 1);
        QCOMPARE(download->error.code, ErrorCode::ServerUnreachable);
        QVERIFY(download->fdClosedAtCompletion);
        QVERIFY(!space.backend->isRetryScheduled());

        // idempotent, and the destructor adds nothing
        space.backend->stop();
        space.backend.reset();
        QTest::qWait(50);
        QCOMPARE(listing->calls, 1);
        QCOMPARE(download->calls, 1);
        QCOMPARE(space.scans.size(), scans);
        QCOMPARE(space.states.size(), states);
        QCOMPARE(space.host.calls().size(), calls);
        QCOMPARE(space.requests.size(), 2);
    }

    void testStopDuringARetryPassSchedulesNoRetry()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        QCOMPARE(space.enumerateAll(space.idOf(QStringLiteral("A"))).size(), 2);
        space.backend->setRetryBackoff(30ms, 30ms);

        space.remote().insert(QStringLiteral("new"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QVERIFY(space.backend->isRetryScheduled());
        // the retry pass is answered only after stop(); a listing hangs
        space.recordRequests([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (getFilePathFromUrl(request.url()).isEmpty()) {
                return delayedPropfind(fakeAm(space.account()), op, request, 150ms);
            }
            return new FakeHangingReply(op, request, fakeAm(space.account()));
        });
        const auto listing = space.requestPage(space.idOf(QStringLiteral("A")));
        QTRY_COMPARE(space.requests.size(), 2);
        QVERIFY(!space.backend->isRetryScheduled());
        const auto scans = space.scans.size();
        const auto states = space.states.size();
        const auto calls = space.host.calls().size();

        space.backend->stop();
        QCOMPARE(listing->calls, 1);
        QCOMPARE(listing->error.code, ErrorCode::ServerUnreachable);
        // the aborted pass neither finishes nor fails into another retry, and writes nothing
        QVERIFY(!space.backend->isRetryScheduled());
        QVERIFY(!space.store.childByName(space.idOf({}), QStringLiteral("new")));
        QTest::qWait(300);
        QVERIFY(!space.store.childByName(space.idOf({}), QStringLiteral("new")));
        QCOMPARE(listing->calls, 1);
        QVERIFY(!space.backend->isRetryScheduled());
        QCOMPARE(space.scans.size(), scans);
        QCOMPARE(space.states.size(), states);
        QCOMPARE(space.host.calls().size(), calls);
        QCOMPARE(space.requests.size(), 2);
    }

    void testBackoffStartsOverAfterACompletePass()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        QCOMPARE(space.enumerateAll(space.idOf({})).size(), 4);
        space.backend->setRetryBackoff(20ms, 5s);

        QElapsedTimer clock;
        clock.start();
        QList<qint64> finishedAt;
        QObject::connect(space.backend.get(), &SpaceService::scanFinished, [&] { finishedAt.append(clock.elapsed()); });
        space.remote().insert(QStringLiteral("new"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        space.backend->requestScan();
        // 20, 40, 80, 160 ms: the next retry would be 320 ms away
        QTRY_VERIFY_WITH_TIMEOUT(finishedAt.size() >= 6, 10000);
        QVERIFY(space.backend->isRetryScheduled());

        // a complete pass: the delays start over
        fakeAm(space.account())->errorPaths().clear();
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());
        QVERIFY(!space.backend->isRetryScheduled());
        space.remote().insert(QStringLiteral("newer"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);
        QVERIFY(space.scan());
        QVERIFY(space.backend->isRetryScheduled());
        const qint64 failedAt = clock.elapsed();
        const auto scans = space.scans.size();
        QTRY_VERIFY_WITH_TIMEOUT(space.scans.size() > scans, 5000);
        // the first delay (20 ms), not the doubled one after six failures (640 ms)
        QVERIFY2(clock.elapsed() - failedAt < 300, qPrintable(QString::number(clock.elapsed() - failedAt)));
        space.backend->stop();
    }

    /** Edits on the server, each downloaded at once: the scan that follows finds the store current and delivers nothing for them.
     * Other edits that nobody downloaded are delivered, each once, and after structural changes the store follows the server.
     */
    void testModelBasedDownloadThenScan_data()
    {
        QTest::addColumn<quint32>("seed");
        for (quint32 seed = 1; seed <= 4; ++seed) {
            QTest::addRow("seed-%u", seed) << seed;
        }
    }

    void testModelBasedDownloadThenScan()
    {
        QFETCH(quint32, seed);
        QRandomGenerator rng(seed);
        const auto context = [&](int round) { return QStringLiteral("seed %1, round %2: ").arg(seed).arg(round); };

        FileInfo remote;
        for (const char *dir : {"A", "B", "C", "A/x", "A/y"}) {
            remote.mkdir(QString::fromLatin1(dir));
        }
        for (const char *file : {"r1", "A/a1", "A/a2", "A/x/x1", "A/y/y1", "B/b1", "B/b2", "C/c1"}) {
            remote.insert(QString::fromLatin1(file), static_cast<quint64>(1 + rng.bounded(30)));
        }
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        // like Finder, open the root and most folders
        QVERIFY(!space.enumerateAll(space.idOf({})).isEmpty());
        for (const char *dir : {"A", "B", "C", "A/x", "A/y"}) {
            if (rng.bounded(100) < 80) {
                space.enumerateAll(space.idOf(QString::fromLatin1(dir)));
            }
        }
        QVERIFY(space.scan());
        QVERIFY(!space.scans.last());

        // the live files of the store, by path
        const auto storedFiles = [&]() {
            QMap<QString, QString> files;
            for (const auto &row : space.store.workingSet({}, -1)) {
                const auto path = space.store.relativePath(row.id);
                if (!row.isDir && path) {
                    files.insert(*path, row.id);
                }
            }
            return files;
        };
        // a file with the id the store has at its path on the server
        const auto onServer = [&](const QString &path, const QString &id) {
            const FileInfo *info = space.remote().find(path);
            return info && !info->isDir && QString::fromUtf8(info->fileId) == id;
        };

        for (int round = 1; round <= 6; ++round) {
            // structural changes first, followed by a scan: the store follows
            const auto names = QStringList{QStringLiteral("n1"), QStringLiteral("n2"), QStringLiteral("n3")};
            const auto dirs = QStringList{QString(), QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C"), QStringLiteral("A/x")};
            for (int i = rng.bounded(3); i > 0; --i) {
                const auto files = storedFiles();
                const auto paths = files.keys();
                switch (rng.bounded(4)) {
                case 0: {
                    const QString dir = dirs.at(rng.bounded(dirs.size()));
                    const QString path = dir.isEmpty() ? names.at(rng.bounded(names.size())) : dir + QLatin1Char('/') + names.at(rng.bounded(names.size()));
                    if (!space.remote().find(path)) {
                        space.remote().insert(path, static_cast<quint64>(1 + rng.bounded(30)));
                    }
                    break;
                }
                case 1: {
                    const QString path = paths.isEmpty() ? QString() : paths.at(rng.bounded(paths.size()));
                    if (!path.isEmpty() && onServer(path, files.value(path))) {
                        space.remote().remove(path);
                    }
                    break;
                }
                case 2: {
                    const QString path = paths.isEmpty() ? QString() : paths.at(rng.bounded(paths.size()));
                    const QString target = QStringLiteral("B/m%1").arg(rng.bounded(1000));
                    if (!path.isEmpty() && onServer(path, files.value(path)) && !space.remote().find(target)) {
                        space.remote().rename(path, target);
                    }
                    break;
                }
                default:
                    break;
                }
            }
            QVERIFY(space.scan());
            QVERIFY2(!space.scans.last(), qPrintable(context(round) + space.scans.last().message));

            // edits that are downloaded at once, and edits that are not
            const auto files = storedFiles();
            QStringList downloaded;
            QStringList edited;
            for (auto it = files.cbegin(); it != files.cend(); ++it) {
                if (!onServer(it.key(), it.value())) {
                    continue;
                }
                const int roll = rng.bounded(100);
                if (roll < 30) {
                    space.remote().setContents(it.key(), static_cast<quint64>(31 + rng.bounded(30)), char('a' + rng.bounded(26)));
                    const auto [fd, path] = space.newDestination();
                    const auto outcome = space.fetch(it.value(), fd);
                    QVERIFY2(!outcome->error, qPrintable(context(round) + outcome->error.message));
                    QCOMPARE(outcome->item.size, static_cast<qint64>(space.remote().find(it.key())->contentSize));
                    downloaded.append(it.value());
                } else if (roll < 45) {
                    space.remote().setContents(it.key(), static_cast<quint64>(61 + rng.bounded(30)), char('a' + rng.bounded(26)));
                    edited.append(it.value());
                }
            }
            const QByteArray anchor = space.store.currentAnchor();
            const int signalled = space.workingSetSignals();
            QVERIFY(space.scan());
            QVERIFY2(!space.scans.last(), qPrintable(context(round) + space.scans.last().message));
            const auto batch = space.store.changesSince(anchor, 1000);
            QVERIFY(!batch.expired);
            QVERIFY2(batch.deletedIds.isEmpty(), qPrintable(context(round) + QStringLiteral("deletes after downloads")));
            QStringList updated;
            for (const auto &row : batch.updated) {
                updated.append(row.id);
            }
            updated.sort();
            edited.sort();
            // exactly the edits nobody downloaded, none of the downloaded files
            QCOMPARE(updated, edited);
            for (const auto &id : std::as_const(downloaded)) {
                QVERIFY2(!updated.contains(id), qPrintable(context(round) + QStringLiteral("downloaded file reported again")));
            }
            if (edited.isEmpty()) {
                QCOMPARE(space.workingSetSignals(), signalled);
            }
            // every stored file is the server's
            for (const auto &row : space.store.workingSet({}, -1)) {
                const auto path = space.store.relativePath(row.id);
                const FileInfo *info = (path && !row.isDir) ? space.remote().find(*path) : nullptr;
                if (!row.isDir) {
                    QVERIFY2(info, qPrintable(context(round) + QStringLiteral("stored file %1 is not on the server").arg(row.name)));
                    QCOMPARE(row.etag, QString::fromUtf8(info->etag));
                    QCOMPARE(row.size, static_cast<qint64>(info->contentSize));
                }
            }
        }
    }
};

QTEST_GUILESS_MAIN(TestSpaceBackend)
#include "testspacebackend.moc"
