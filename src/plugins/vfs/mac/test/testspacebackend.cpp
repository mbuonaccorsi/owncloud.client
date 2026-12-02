// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "spacebackend.h"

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
                }
                requests.append({verb, getFilePathFromUrl(request.url()), request.rawHeader("Depth")});
                return extra ? extra(op, request, device) : nullptr;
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

    static QByteArray contents(const QString &path)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            return QByteArrayLiteral("<unreadable>");
        }
        return file.readAll();
    }

private:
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
        QVERIFY(!space.backend->writable());

        const auto outcome = space.start();
        QCOMPARE(outcome->calls, 1);
        QVERIFY2(!outcome->error, qPrintable(outcome->error.message));
        QCOMPARE(space.propfinds(), QStringList({QStringLiteral("@0")}));

        const QString rootId = space.idOf({});
        QCOMPARE(outcome->item.id, rootId);
        QCOMPARE(outcome->item.parentId, rootContainerId());
        QCOMPARE(outcome->item.name, folderName);
        QVERIFY(outcome->item.isDir);
        QCOMPARE(outcome->item.caps, FileProvider::Capabilities(Capability::AllowsReading | Capability::AllowsContentEnumerating));

        const auto root = space.store.item(rootId);
        QVERIFY(root);
        QCOMPARE(root->parentId, rootContainerId());
        QCOMPARE(root->name, folderName);
        QCOMPARE(root->spaceId, spaceId);
        QCOMPARE(root->etag, QString::fromUtf8(space.remote().etag));
        QVERIFY(root->childrenEtag.isNull());
        QCOMPARE(outcome->item, toItem(*root, false));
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
        QCOMPARE(outcome->item, toItem(*space.store.item(space.idOf(QStringLiteral("A"))), false));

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
            // read-only: reading and enumerating only
            QCOMPARE(item.caps, FileProvider::Capabilities(Capability::AllowsReading | Capability::AllowsContentEnumerating));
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
            QCOMPARE(item.caps, FileProvider::Capabilities(Capability::AllowsReading | Capability::AllowsEvicting));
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
        QCOMPARE(toItem(*row, false).contentVersion, fetched->item.contentVersion);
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
        QCOMPARE(outcome->item, toItem(before, false));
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
        QCOMPARE(outcome->item, toItem(*space.store.item(a1), false));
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

    void testWritesAreNotPermitted()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(!space.start()->error);
        space.requests.clear();

        const auto [createFd, createPath] = space.newDestination();
        int calls = 0;
        space.backend->createItem(
            {}, ItemField::Contents, createFd, 0, QStringLiteral("t1"), [&](const Error &error, const Item &, quint64 remaining, bool shouldFetch) {
                ++calls;
                QCOMPARE(error.code, ErrorCode::NotPermitted);
                QCOMPARE(remaining, quint64(0));
                QVERIFY(!shouldFetch);
            });
        QCOMPARE(calls, 1);
        QVERIFY(isClosed(createFd));

        const auto [modifyFd, modifyPath] = space.newDestination();
        space.backend->modifyItem({}, {}, ItemField::Contents, modifyFd, 0, QStringLiteral("t2"), [&](const Error &error, const Item &, quint64, bool) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::NotPermitted);
        });
        QCOMPARE(calls, 2);
        QVERIFY(isClosed(modifyFd));

        space.backend->createItem({}, 0, -1, 0, QString(), [&](const Error &error, const Item &, quint64, bool) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::NotPermitted);
        });
        space.backend->deleteItem(space.idOf({}), {}, 0, [&](const Error &error) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::NotPermitted);
        });
        space.backend->performAction(QStringLiteral("pin"), {space.idOf({})}, [&](const Error &error) {
            ++calls;
            QCOMPARE(error.code, ErrorCode::NotPermitted);
        });
        QCOMPARE(calls, 5);
        QVERIFY(space.requests.isEmpty());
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

        // 401: scanFinished(NotAuthenticated), Error
        fakeAm(space.account())->errorPaths().insert(QString(), 401);
        QVERIFY(space.scan());
        QCOMPARE(space.scans.last().code, ErrorCode::NotAuthenticated);
        QCOMPARE(space.states.last().first, Vfs::BackendState::Error);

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
