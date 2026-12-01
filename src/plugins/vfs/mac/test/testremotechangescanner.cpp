// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "remotechangescanner.h"

#include "itemstore.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QtTest>

#include <memory>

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

/// One request the fake server saw.
struct Request
{
    QByteArray verb;
    QString path;
    QByteArray depth;
};

QStringList propfindPaths(const QList<Request> &requests)
{
    QStringList paths;
    for (const auto &request : requests) {
        if (request.verb == "PROPFIND") {
            paths.append(request.path);
        }
    }
    return paths;
}

/// The id of the remote item at path ("" for the root).
QString idOf(FileInfo &remote, const QString &path)
{
    const FileInfo *info = path.isEmpty() ? &remote : remote.find(path);
    return info ? QString::fromUtf8(info->fileId) : QString();
}

RemoteItem remoteItem(const QString &id, const QString &name, bool isDir = false)
{
    RemoteItem item;
    item.id = id;
    item.name = name;
    item.etag = QStringLiteral("etag-") + id;
    item.isDir = isDir;
    item.perms = RemotePermissions::fromServerString(QStringLiteral("RDNVCKW"));
    return item;
}

/// A Space backed by a FakeAM account and a real ItemStore, scanned with a RemoteChangeScanner.
class Space
{
public:
    explicit Space(const FileInfo &remote)
        : _accountState(createDummyAccountWithFileSupport(remote))
    {
        _opened = static_cast<bool>(_store.open(_dir.filePath(QStringLiteral("items.db"))));
        fakeAm(account())->setOverride([this](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            QByteArray verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
            if (verb.isEmpty() && op == QNetworkAccessManager::GetOperation) {
                verb = "GET";
            }
            requests.append({verb, getFilePathFromUrl(request.url()), request.rawHeader("Depth")});
            return nullptr;
        });
        _scanner = std::make_unique<RemoteChangeScanner>(account(), spaceId, &_store);
        QObject::connect(_scanner.get(), &RemoteChangeScanner::finished, [this](const Error &error, bool changed) {
            ++finishedCount;
            lastError = error;
            lastChanged = changed;
        });
        QObject::connect(_scanner.get(), &RemoteChangeScanner::walking, [this] { ++walkingCount; });
    }

    bool opened() const { return _opened; }
    Account *account() const { return _accountState->account(); }
    FileInfo &remote() { return fakeAm(account())->currentRemoteState(); }
    ItemStore &store() { return _store; }
    RemoteChangeScanner &scanner() { return *_scanner; }

    /// The Space row and root row as DomainController and SpaceBackend::start() leave them; rootListed: the root was enumerated.
    void seed(bool rootListed = true)
    {
        _store.upsertSpace(SpaceRow{spaceId, idOf(remote(), {}), account()->davUrl(), folderName, {}});
        StoredItem root;
        root.id = idOf(remote(), {});
        root.spaceId = spaceId;
        root.parentId = rootContainerId();
        root.name = folderName;
        root.isDir = true;
        root.etag = QStringLiteral("seed");
        root.perms = QStringLiteral("RDNVCK");
        _store.upsert(root);
        if (rootListed) {
            _store.setChildrenEtag(root.id, QStringLiteral("seed"));
        }
    }

    /// Runs one pass; false when it didn't finish.
    bool scan()
    {
        const int before = finishedCount;
        _scanner->start();
        return QTest::qWaitFor([&] { return finishedCount > before; }, 10s);
    }

    /// Seeds a listed root, scans, then lists each of dirs (parents first) as if the user had opened them.
    bool prepare(const QStringList &dirs)
    {
        seed();
        if (!scan() || lastError) {
            return false;
        }
        for (const auto &dir : dirs) {
            const QString id = idOf(remote(), dir);
            if (!_store.item(id) || !_store.setChildrenEtag(id, QStringLiteral("seed"))) {
                return false;
            }
            resetLastRootEtag();
            if (!scan() || lastError) {
                return false;
            }
        }
        requests.clear();
        return true;
    }

    void resetLastRootEtag()
    {
        auto row = *_store.space(spaceId);
        row.lastRootEtag.clear();
        _store.upsertSpace(row);
    }

    QString lastRootEtag() { return _store.space(spaceId)->lastRootEtag; }

    std::optional<StoredItem> row(const QString &path) { return _store.item(idOf(remote(), path)); }

    QList<Request> requests;
    int finishedCount = 0;
    int walkingCount = 0;
    Error lastError;
    bool lastChanged = false;

private:
    QTemporaryDir _dir = TestUtils::createTempDir();
    TestUtils::TestUtilsPrivate::AccountStateRaii _accountState;
    ItemStore _store;
    bool _opened = false;
    std::unique_ptr<RemoteChangeScanner> _scanner;
};

}

class TestRemoteChangeScanner : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testUnchangedRootEtagIsOnePropfind()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QString rootEtag = QString::fromUtf8(space.remote().etag);
        QCOMPARE(space.lastRootEtag(), rootEtag);
        const qint64 seq = space.store().currentSeq();
        const int walks = space.walkingCount;

        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(!space.lastChanged);
        QCOMPARE(space.requests.size(), 1);
        QCOMPARE(space.requests.first().verb, QByteArray("PROPFIND"));
        QCOMPARE(space.requests.first().path, QString());
        QCOMPARE(space.requests.first().depth, QByteArray("1"));
        QCOMPARE(space.store().currentSeq(), seq);
        QCOMPARE(space.walkingCount, walks);
        QCOMPARE(space.lastRootEtag(), rootEtag);
    }

    void testOnlyChangedListedDirectoriesAreWalked()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        // A and C listed, B and S not
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        QVERIFY(!space.row(QStringLiteral("B/b1")));
        const QString oldBEtag = space.row(QStringLiteral("B"))->etag;

        space.remote().setContents(QStringLiteral("A/a1"), 10_B);
        space.remote().setContents(QStringLiteral("B/b1"), 10_B);
        const int walks = space.walkingCount;
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.lastChanged);
        QCOMPARE(space.walkingCount, walks + 1);

        // the root and A; not the unlisted B, not the unchanged C
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A")}));
        QCOMPARE(space.row(QStringLiteral("A/a1"))->size, 10);
        // the unlisted directory just gets its new etag
        QCOMPARE(space.row(QStringLiteral("B"))->etag, QString::fromUtf8(space.remote().find(QStringLiteral("B"))->etag));
        QVERIFY(space.row(QStringLiteral("B"))->etag != oldBEtag);
        QVERIFY(space.row(QStringLiteral("B"))->childrenEtag.isNull());
        QVERIFY(!space.row(QStringLiteral("B/b1")));
        // A's children_etag follows
        QCOMPARE(space.row(QStringLiteral("A"))->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testNestedChangeWalksThePath()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/sub"));
        remote.insert(QStringLiteral("A/sub/f"), 4_B);
        remote.insert(QStringLiteral("A/g"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/sub")}));

        space.remote().setContents(QStringLiteral("A/sub/f"), 9_B);
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("A/sub")}));
        QCOMPARE(space.row(QStringLiteral("A/sub/f"))->size, 9);
    }

    void testRemoteAdd()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().insert(QStringLiteral("A/new"), 7_B);
        space.remote().mkdir(QStringLiteral("A/newdir"));
        QVERIFY(space.scan());
        QVERIFY(space.lastChanged);

        const auto added = space.row(QStringLiteral("A/new"));
        QVERIFY(added);
        QCOMPARE(added->parentId, idOf(space.remote(), QStringLiteral("A")));
        QCOMPARE(added->name, QStringLiteral("new"));
        QCOMPARE(added->size, 7);
        QCOMPARE(added->spaceId, spaceId);
        const auto dir = space.row(QStringLiteral("A/newdir"));
        QVERIFY(dir && dir->isDir);
        QVERIFY(dir->childrenEtag.isNull());

        const auto batch = space.store().changesSince(anchor, 100);
        QCOMPARE(batch.updated.size(), 2);
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testRemoteEdit()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().setContents(QStringLiteral("A/a1"), 33_B);
        space.remote().find(QStringLiteral("A/a1"))->checksums = "SHA1:0123456789abcdef";
        QVERIFY(space.scan());

        const auto edited = space.row(QStringLiteral("A/a1"));
        QCOMPARE(edited->size, 33);
        QCOMPARE(edited->etag, QString::fromUtf8(space.remote().find(QStringLiteral("A/a1"))->etag));
        QCOMPARE(edited->checksum, QByteArray("SHA1:0123456789abcdef"));
        const auto batch = space.store().changesSince(anchor, 100);
        // the file only: a directory's etag is not wire-visible
        QCOMPARE(batch.updated.size(), 1);
        QCOMPARE(batch.updated.first().id, edited->id);
    }

    void testRemoteRename()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QString id = idOf(space.remote(), QStringLiteral("A/a2"));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().rename(QStringLiteral("A/a2"), QStringLiteral("A/renamed"));
        QVERIFY(space.scan());

        const auto row = space.store().item(id);
        QVERIFY(row);
        QCOMPARE(row->name, QStringLiteral("renamed"));
        const auto batch = space.store().changesSince(anchor, 100);
        QCOMPARE(batch.updated.size(), 1);
        QCOMPARE(batch.updated.first().id, id);
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testRemoteMoveIsOneUpdate()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString id = idOf(space.remote(), QStringLiteral("A/a1"));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().rename(QStringLiteral("A/a1"), QStringLiteral("C/moved"));
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));

        const auto row = space.store().item(id);
        QVERIFY(row);
        QCOMPARE(row->parentId, idOf(space.remote(), QStringLiteral("C")));
        QCOMPARE(row->name, QStringLiteral("moved"));
        const auto batch = space.store().changesSince(anchor, 100);
        QCOMPARE(batch.updated.size(), 1);
        QCOMPARE(batch.updated.first().id, id);
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testMoveOfAListedDirectoryKeepsItsChildren()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString aId = idOf(space.remote(), QStringLiteral("A"));
        const QString a1Id = idOf(space.remote(), QStringLiteral("A/a1"));

        space.remote().rename(QStringLiteral("A"), QStringLiteral("C/A"));
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(space.store().item(aId)->parentId, idOf(space.remote(), QStringLiteral("C")));
        // its children are untouched: same parent id
        QVERIFY(space.store().item(a1Id));
        QCOMPARE(space.store().relativePath(a1Id), QStringLiteral("C/A/a1"));
    }

    void testRemoteDeleteTombstonesTheSubtree()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QString aId = idOf(space.remote(), QStringLiteral("A"));
        const QString a1Id = idOf(space.remote(), QStringLiteral("A/a1"));
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        const QString b1Id = idOf(space.remote(), QStringLiteral("B/b1"));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().remove(QStringLiteral("A"));
        space.remote().remove(QStringLiteral("B/b1"));
        QVERIFY(space.scan());
        QVERIFY(space.lastChanged);

        QVERIFY(!space.store().item(aId));
        QVERIFY(!space.store().item(a1Id));
        QVERIFY(!space.store().item(a2Id));
        QVERIFY(space.store().item(aId, /*includeDeleted=*/true)->deleted);
        // B is unlisted: its children were never stored
        QVERIFY(!space.store().item(b1Id, true));
        const auto batch = space.store().changesSince(anchor, 100);
        QCOMPARE(QSet<QString>(batch.deletedIds.cbegin(), batch.deletedIds.cend()), QSet<QString>({aId, a1Id, a2Id}));
    }

    void testFailedListingKeepsLastRootEtag()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString lastRootEtag = space.lastRootEtag();
        const QString c1Id = idOf(space.remote(), QStringLiteral("C/c1"));
        const QString c2Id = idOf(space.remote(), QStringLiteral("C/c2"));
        const QString cChildrenEtag = space.row(QStringLiteral("C"))->childrenEtag;

        space.remote().insert(QStringLiteral("A/new"), 3_B);
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("C/c1"));
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("C")}));

        // last_root_etag untouched: the next poll retries
        QCOMPARE(space.lastRootEtag(), lastRootEtag);
        // what was listed is committed and delivered
        QVERIFY(space.lastChanged);
        QVERIFY(space.row(QStringLiteral("A/new")));
        QVERIFY(!space.store().item(idOf(space.remote(), QStringLiteral("A/a2"))));
        // C's rows are as before
        QVERIFY(space.store().item(c1Id));
        QVERIFY(space.store().item(c2Id));
        QCOMPARE(space.row(QStringLiteral("C"))->childrenEtag, cChildrenEtag);
        // no children_etag was recorded, so the next pass lists A again
        QVERIFY(space.row(QStringLiteral("A"))->childrenEtag != QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));

        fakeAm(space.account())->errorPaths().clear();
        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("C")}));
        QVERIFY(!space.store().item(c1Id));
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testFailedRootListingWritesNothing()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({}));
        const QString lastRootEtag = space.lastRootEtag();
        const qint64 seq = space.store().currentSeq();
        space.remote().insert(QStringLiteral("x"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 503);

        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::ServerUnreachable);
        QVERIFY(!space.lastChanged);
        QCOMPARE(space.lastRootEtag(), lastRootEtag);
        QCOMPARE(space.store().currentSeq(), seq);
    }

    void testUnauthorizedScan()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({}));
        space.remote().insert(QStringLiteral("x"), 1_B);
        fakeAm(space.account())->errorPaths().insert(QString(), 401);
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::NotAuthenticated);
    }

    void testRootNameAndParentSurviveAScan()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({}));
        const QString rootId = idOf(space.remote(), {});
        const qint64 metaRev = space.store().item(rootId)->metaRev;

        space.remote().insert(QStringLiteral("x"), 1_B);
        space.remote().permissions = RemotePermissions::fromServerString(QStringLiteral("RDNVCK"));
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));

        const auto root = space.store().item(rootId);
        QCOMPARE(root->name, folderName);
        QCOMPARE(root->parentId, rootContainerId());
        QCOMPARE(root->etag, QString::fromUtf8(space.remote().etag));
        QCOMPARE(root->perms, RemotePermissions::fromServerString(QStringLiteral("RDNVCK")).toString());
        QCOMPARE(root->childrenEtag, QString::fromUtf8(space.remote().etag));
        QCOMPARE(root->metaRev, metaRev);
        QCOMPARE(space.store().space(spaceId)->folderName, folderName);
    }

    void testUnlistedRootOnlyGetsItsEtag()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        space.seed(/*rootListed=*/false);
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(propfindPaths(space.requests), QStringList({QString()}));
        // nobody asked for the root's children: none stored
        QVERIFY(space.store().children(idOf(space.remote(), {}), {}, -1).isEmpty());
        QCOMPARE(space.store().item(idOf(space.remote(), {}))->etag, QString::fromUtf8(space.remote().etag));
        QVERIFY(space.store().item(idOf(space.remote(), {}))->childrenEtag.isNull());
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testSelfIdMismatchFails()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const QString oldA = idOf(space.remote(), QStringLiteral("A"));
        // A is replaced by another directory of the same name between two listings
        fakeAm(space.account())->setOverride([&](QNetworkAccessManager::Operation, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            const QString path = getFilePathFromUrl(request.url());
            space.requests.append({"PROPFIND", path, request.rawHeader("Depth")});
            if (path == QStringLiteral("A")) {
                space.remote().find(QStringLiteral("A"))->fileId = "replacement";
            }
            return nullptr;
        });
        space.remote().insert(QStringLiteral("A/new"), 1_B);
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.store().item(oldA));
        QVERIFY(!space.store().item(QStringLiteral("replacement")));
    }

    void testAbortWritesAndEmitsNothing()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A")}));
        const qint64 seq = space.store().currentSeq();
        const int finished = space.finishedCount;
        space.remote().insert(QStringLiteral("A/new"), 1_B);
        fakeAm(space.account())->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            space.requests.append({"PROPFIND", getFilePathFromUrl(request.url()), request.rawHeader("Depth")});
            if (getFilePathFromUrl(request.url()) == QStringLiteral("A")) {
                return new FakeHangingReply(op, request, fakeAm(space.account()));
            }
            return nullptr;
        });

        space.scanner().start();
        QTRY_COMPARE(propfindPaths(space.requests).size(), 2);
        QVERIFY(space.scanner().isRunning());
        space.scanner().abort();
        QVERIFY(!space.scanner().isRunning());
        QTest::qWait(50);
        QCOMPARE(space.finishedCount, finished);
        QCOMPARE(space.store().currentSeq(), seq);
        QVERIFY(!space.row(QStringLiteral("A/new")));

        // a new pass can start
        fakeAm(space.account())->setOverride({});
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.row(QStringLiteral("A/new")));
    }

    void testMissingSpaceFailsAsynchronously()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        space.scanner().start();
        QCOMPARE(space.finishedCount, 0);
        QTRY_COMPARE(space.finishedCount, 1);
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.requests.isEmpty());
    }

    void testClashKey()
    {
        QCOMPARE(clashKey(QStringLiteral("Readme.TXT")), clashKey(QStringLiteral("readme.txt")));
        // NFD and NFC of "é"
        QCOMPARE(clashKey(QStringLiteral("caf") + QStringLiteral("é")), clashKey(QStringLiteral("café")));
        QVERIFY(clashKey(QStringLiteral("a")) != clashKey(QStringLiteral("b")));
    }

    void testApplyListingsWithholdsClashes()
    {
        QTemporaryDir dir = TestUtils::createTempDir();
        ItemStore store;
        QVERIFY(store.open(dir.filePath(QStringLiteral("items.db"))));
        const SpaceRow space{spaceId, QStringLiteral("root"), QUrl(QStringLiteral("http://localhost/dav")), folderName, {}};
        QVERIFY(store.upsertSpace(space));
        StoredItem root;
        root.id = QStringLiteral("root");
        root.spaceId = spaceId;
        root.parentId = rootContainerId();
        root.name = folderName;
        root.isDir = true;
        QVERIFY(store.upsert(root) > 0);

        DirectoryListing listing{QStringLiteral("root"), remoteItem(QStringLiteral("root"), QString(), true),
            {remoteItem(QStringLiteral("1"), QStringLiteral("Report.txt")), remoteItem(QStringLiteral("2"), QStringLiteral("report.txt")),
                remoteItem(QStringLiteral("3"), QStringLiteral("café")), remoteItem(QStringLiteral("4"), QStringLiteral("café")),
                remoteItem(QStringLiteral("5"), QStringLiteral("other"))},
            true};
        auto result = applyListings(&store, space, {listing}, true, QString());
        QVERIFY(result.ok);
        QVERIFY(result.changed);
        // the first of each clash in the server's order is kept
        QCOMPARE(result.withheld.value(QStringLiteral("root")), QStringList({QStringLiteral("report.txt"), QStringLiteral("café")}));
        QVERIFY(store.item(QStringLiteral("1")));
        QVERIFY(!store.item(QStringLiteral("2"), true));
        QVERIFY(store.item(QStringLiteral("3")));
        QVERIFY(!store.item(QStringLiteral("4"), true));
        // the root row keeps its name and parent
        QCOMPARE(store.item(QStringLiteral("root"))->name, folderName);
        QCOMPARE(store.item(QStringLiteral("root"))->parentId, rootContainerId());
        QCOMPARE(store.item(QStringLiteral("root"))->childrenEtag, QStringLiteral("etag-root"));

        // the stored one keeps its place even when the server now lists the other first
        listing.children = {remoteItem(QStringLiteral("2"), QStringLiteral("report.txt")), remoteItem(QStringLiteral("1"), QStringLiteral("Report.txt")),
            remoteItem(QStringLiteral("5"), QStringLiteral("other"))};
        result = applyListings(&store, space, {listing}, true, QString());
        QVERIFY(result.ok);
        QCOMPARE(result.withheld.value(QStringLiteral("root")), QStringList({QStringLiteral("report.txt")}));
        QVERIFY(store.item(QStringLiteral("1")));
        QVERIFY(!store.item(QStringLiteral("2"), true));
        // 3 is gone from the listing: tombstoned
        QVERIFY(!store.item(QStringLiteral("3")));

        // without a clash, nothing is withheld
        listing.children = {remoteItem(QStringLiteral("1"), QStringLiteral("Report.txt")), remoteItem(QStringLiteral("5"), QStringLiteral("other"))};
        result = applyListings(&store, space, {listing}, true, QStringLiteral("root-etag"));
        QVERIFY(result.ok);
        QVERIFY(result.withheld.contains(QStringLiteral("root")));
        QVERIFY(result.withheld.value(QStringLiteral("root")).isEmpty());
        QCOMPARE(store.space(spaceId)->lastRootEtag, QStringLiteral("root-etag"));
    }

    void testApplyListingsIsOneTransaction()
    {
        QTemporaryDir dir = TestUtils::createTempDir();
        ItemStore store;
        QVERIFY(store.open(dir.filePath(QStringLiteral("items.db"))));
        const SpaceRow space{spaceId, QStringLiteral("root"), QUrl(QStringLiteral("http://localhost/dav")), folderName, {}};
        QVERIFY(store.upsertSpace(space));
        StoredItem root;
        root.id = QStringLiteral("root");
        root.spaceId = spaceId;
        root.parentId = rootContainerId();
        root.name = folderName;
        root.isDir = true;
        QVERIFY(store.upsert(root) > 0);
        const qint64 seq = store.currentSeq();

        // an item without id fails its upsert: nothing of the listing persists
        auto broken = remoteItem(QString(), QStringLiteral("broken"));
        const DirectoryListing listing{
            QStringLiteral("root"), remoteItem(QStringLiteral("root"), QString(), true), {remoteItem(QStringLiteral("1"), QStringLiteral("ok")), broken}, true};
        const auto result = applyListings(&store, space, {listing}, true, QStringLiteral("root-etag"));
        QVERIFY(!result.ok);
        QVERIFY(!store.item(QStringLiteral("1"), true));
        QCOMPARE(store.currentSeq(), seq);
        QVERIFY(store.space(spaceId)->lastRootEtag.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestRemoteChangeScanner)
#include "testremotechangescanner.moc"
