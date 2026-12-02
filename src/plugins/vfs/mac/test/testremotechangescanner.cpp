// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "remotechangescanner.h"

#include "itemstore.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QtTest>

#include <functional>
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

QStringList idsOf(const QList<StoredItem> &items)
{
    QStringList ids;
    for (const auto &item : items) {
        ids.append(item.id);
    }
    return ids;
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

/// An unguarded listing of the directory dirId with these children.
DirectoryListing listingOf(const QString &dirId, const QList<RemoteItem> &children)
{
    DirectoryListing listing;
    listing.dirId = dirId;
    listing.self = remoteItem(dirId, QString(), true);
    listing.children = children;
    return listing;
}

ApplyOptions withLastRootEtag(const QString &etag)
{
    ApplyOptions options;
    options.lastRootEtag = etag;
    return options;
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
            if (onRequest) {
                // may replace itself
                const auto hook = onRequest;
                hook(getFilePathFromUrl(request.url()));
            }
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

    /// Runs one pass; false when it didn't finish or left two live rows with the same (parent, name).
    bool scan()
    {
        const int before = finishedCount;
        _scanner->start();
        return QTest::qWaitFor([&] { return finishedCount > before; }, 10s) && uniqueNames();
    }

    /// The invariant: never two live rows with the same (parent, name).
    bool uniqueNames()
    {
        QSet<QString> keys;
        for (const auto &row : _store.workingSet({}, -1)) {
            const QString key = row.parentId + QChar::Null + row.name;
            if (keys.contains(key)) {
                qWarning() << "two live rows named" << row.name << "under" << row.parentId;
                return false;
            }
            keys.insert(key);
        }
        return true;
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
            // the walk reaches dir only through ancestors that look changed
            const auto components = dir.split(QLatin1Char('/'));
            for (qsizetype i = 1; i < components.size(); ++i) {
                if (!_store.setChildrenEtag(idOf(remote(), components.mid(0, i).join(QLatin1Char('/'))), QStringLiteral("seed"))) {
                    return false;
                }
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
    /// Called with the path of each request, before it is answered: changes made here happen "while the scan walks".
    std::function<void(const QString &path)> onRequest;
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
        const QString aChildrenEtag = space.row(QStringLiteral("A"))->childrenEtag;
        const QString a2Before = idOf(space.remote(), QStringLiteral("A/a2"));

        space.remote().insert(QStringLiteral("A/new"), 3_B);
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("C/c1"));
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("C")}));

        // last_root_etag untouched: the next poll retries
        QCOMPARE(space.lastRootEtag(), lastRootEtag);
        // the upserts of what was listed are committed and delivered
        QVERIFY(space.lastChanged);
        QVERIFY(space.row(QStringLiteral("A/new")));
        // but nothing is deleted on the strength of a partial view
        QVERIFY(space.store().item(a2Before));
        QVERIFY(space.store().item(c1Id));
        QVERIFY(space.store().item(c2Id));
        QCOMPARE(space.row(QStringLiteral("C"))->childrenEtag, cChildrenEtag);
        // no children_etag was recorded, not even for A, so the next pass lists A again
        QCOMPARE(space.row(QStringLiteral("A"))->childrenEtag, aChildrenEtag);

        fakeAm(space.account())->errorPaths().clear();
        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("C")}));
        QVERIFY(!space.store().item(a2Before));
        QVERIFY(!space.store().item(c1Id));
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
        QCOMPARE(space.row(QStringLiteral("A"))->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
    }

    void testMoveIntoAFailedDirectoryLosesNothing()
    {
        // a listed D moves from A to C while C's listing fails: nothing may be tombstoned
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/D"));
        remote.insert(QStringLiteral("A/D/d1"), 4_B);
        remote.insert(QStringLiteral("A/D/d2"), 4_B);
        remote.mkdir(QStringLiteral("C"));
        remote.insert(QStringLiteral("C/c1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/D"), QStringLiteral("C")}));
        const QString dId = idOf(space.remote(), QStringLiteral("A/D"));
        const QString d1Id = idOf(space.remote(), QStringLiteral("A/D/d1"));
        QVERIFY(space.store().item(d1Id));
        const QByteArray anchor = space.store().currentAnchor();

        space.remote().rename(QStringLiteral("A/D"), QStringLiteral("C/D"));
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QVERIFY(space.store().item(dId));
        QVERIFY(space.store().item(d1Id));
        QVERIFY(space.store().changesSince(anchor, 100).deletedIds.isEmpty());

        fakeAm(space.account())->errorPaths().clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(space.store().item(dId)->parentId, idOf(space.remote(), QStringLiteral("C")));
        QVERIFY(space.store().item(d1Id));
        QCOMPARE(space.store().relativePath(d1Id), QStringLiteral("C/D/d1"));
        // D stays listed: a later change inside it is still found
        QVERIFY(!space.store().item(dId)->childrenEtag.isNull());
        const auto batch = space.store().changesSince(anchor, 100);
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(idsOf(batch.updated), QStringList({dId}));

        space.remote().insert(QStringLiteral("C/D/d3"), 1_B);
        QVERIFY(space.scan());
        QVERIFY(space.row(QStringLiteral("C/D/d3")));
    }

    void testPermanentlyFailingDirectory()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C"), QStringLiteral("S")}));
        const QString lastRootEtag = space.lastRootEtag();
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        const QString cChildrenEtag = space.row(QStringLiteral("C"))->childrenEtag;
        const qint64 c1Size = space.row(QStringLiteral("C/c1"))->size;
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().setContents(QStringLiteral("S/s1"), 77_B);
        space.remote().setContents(QStringLiteral("C/c1"), 5_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);

        for (int pass = 1; pass <= 2; ++pass) {
            space.requests.clear();
            QVERIFY(space.scan());
            QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
            // the walk goes on past C into its later sibling
            QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("C"), QStringLiteral("S")}));
            QCOMPARE(space.row(QStringLiteral("S/s1"))->size, 77);
            // deletions held back, nothing marked listed
            QVERIFY2(space.store().item(a2Id), qPrintable(QString::number(pass)));
            QCOMPARE(space.lastRootEtag(), lastRootEtag);
            QCOMPARE(space.row(QStringLiteral("C"))->childrenEtag, cChildrenEtag);
        }

        // the third failing pass delivers the deletions elsewhere
        space.requests.clear();
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QVERIFY(!space.store().item(a2Id));
        QCOMPARE(space.row(QStringLiteral("A"))->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
        QCOMPARE(space.row(QStringLiteral("S"))->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("S"))->etag));
        // C and the path to it stay unlisted-looking; C's own rows are untouched
        QCOMPARE(space.row(QStringLiteral("C"))->childrenEtag, cChildrenEtag);
        QCOMPARE(space.row(QStringLiteral("C/c1"))->size, c1Size);
        QCOMPARE(space.lastRootEtag(), lastRootEtag);

        // and the scan keeps coming back to C without completing
        space.requests.clear();
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("C")}));
        QCOMPARE(space.lastRootEtag(), lastRootEtag);

        // recovered: complete, and the count starts over
        fakeAm(space.account())->errorPaths().clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(space.row(QStringLiteral("C/c1"))->size, 5);
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
        const QString a1Id = idOf(space.remote(), QStringLiteral("A/a1"));
        space.remote().remove(QStringLiteral("A/a1"));
        space.remote().setContents(QStringLiteral("C/c2"), 5_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);
        QVERIFY(space.scan());
        QVERIFY(space.store().item(a1Id));
    }

    void testNotAuthenticatedKeepsQueuedDirectoriesReachable()
    {
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/Q"));
        remote.insert(QStringLiteral("A/Q/q1"), 4_B);
        remote.insert(QStringLiteral("A/a1"), 4_B);
        remote.mkdir(QStringLiteral("C"));
        remote.insert(QStringLiteral("C/c1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/Q"), QStringLiteral("C")}));
        QVERIFY(space.row(QStringLiteral("A/Q/q1")));
        // three failing passes: deletions and children_etag are applied from now on
        space.remote().setContents(QStringLiteral("C/c1"), 5_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);
        for (int i = 0; i < RemoteChangeScanner::FailedPassesBeforeTombstones; ++i) {
            QVERIFY(space.scan());
        }

        // a change below A/Q; the token expires as the walk reaches C, before A/Q is listed
        space.remote().setContents(QStringLiteral("A/Q/q1"), 99_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 401);
        space.requests.clear();
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::NotAuthenticated);
        // distinct paths: the network layer re-sends a 401 request while it refreshes credentials
        auto listed = propfindPaths(space.requests);
        listed.removeDuplicates();
        QCOMPARE(listed, QStringList({QString(), QStringLiteral("A"), QStringLiteral("C")}));
        // A/Q was queued, not listed: A keeps its old children_etag, so a later pass gets there
        QVERIFY(space.row(QStringLiteral("A"))->childrenEtag != QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));

        fakeAm(space.account())->errorPaths().clear();
        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(propfindPaths(space.requests).contains(QStringLiteral("A/Q")));
        QCOMPARE(space.row(QStringLiteral("A/Q/q1"))->size, 99);
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testForbiddenDirectoryBecomesUnlisted()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString cId = idOf(space.remote(), QStringLiteral("C"));
        const QString c1Id = idOf(space.remote(), QStringLiteral("C/c1"));
        const QString c2Id = idOf(space.remote(), QStringLiteral("C/c2"));
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().setContents(QStringLiteral("C/c1"), 5_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 403);

        QVERIFY(space.scan());
        // not a failure: the pass completes
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
        QVERIFY(!space.store().item(a2Id));
        // C stays, unlisted and empty in the store
        QVERIFY(space.store().item(cId));
        QVERIFY(space.store().item(cId)->childrenEtag.isNull());
        QVERIFY(!space.store().item(c1Id));
        QVERIFY(!space.store().item(c2Id));

        // unlisted: later changes inside it are not walked
        fakeAm(space.account())->errorPaths().clear();
        space.remote().setContents(QStringLiteral("C/c2"), 6_B);
        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY(!space.lastError);
        QCOMPARE(propfindPaths(space.requests), QStringList({QString()}));
    }

    void testPersistent404MakesDirectoryUnlisted()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString cId = idOf(space.remote(), QStringLiteral("C"));
        const QString c1Id = idOf(space.remote(), QStringLiteral("C/c1"));
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        const QString lastRootEtag = space.lastRootEtag();
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().setContents(QStringLiteral("C/c1"), 5_B);
        // the root lists C, but C's own listing answers 404
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 404);

        for (int pass = 1; pass <= 2; ++pass) {
            QVERIFY(space.scan());
            QCOMPARE(space.lastError.code, ErrorCode::NoSuchItem);
            // transient: C keeps its rows, deletions are held back
            QVERIFY(!space.store().item(cId)->childrenEtag.isNull());
            QVERIFY(space.store().item(c1Id));
            QVERIFY(space.store().item(a2Id));
            QCOMPARE(space.lastRootEtag(), lastRootEtag);
        }
        // the third pass treats it like a 403, and completes
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.store().item(cId));
        QVERIFY(space.store().item(cId)->childrenEtag.isNull());
        QVERIFY(!space.store().item(c1Id));
        QVERIFY(!space.store().item(a2Id));
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testSameNameReplacementDuringAnIncompletePass()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString aId = idOf(space.remote(), QStringLiteral("A"));
        const QString oldId = idOf(space.remote(), QStringLiteral("A/a1"));
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("A/a1"));
        space.remote().insert(QStringLiteral("A/a1"), 5_B);
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().insert(QStringLiteral("A/A2"), 5_B);
        const QString newId = idOf(space.remote(), QStringLiteral("A/a1"));
        QVERIFY(newId != oldId);
        space.remote().setContents(QStringLiteral("C/c1"), 5_B);
        fakeAm(space.account())->errorPaths().insert(QStringLiteral("C"), 500);

        // scan() checks that no two live rows share a name
        QVERIFY(space.scan());
        QCOMPARE(space.lastError.code, ErrorCode::CannotSynchronize);
        QStringList named;
        for (const auto &row : space.store().children(aId, {}, -1)) {
            if (row.name == QStringLiteral("a1")) {
                named.append(row.id);
            }
        }
        QCOMPARE(named, QStringList({newId}));
        QVERIFY(!space.store().item(oldId));
        // a case-only clash is a replacement too
        QVERIFY(!space.store().item(a2Id));
        QVERIFY(space.row(QStringLiteral("A/A2")));
    }

    void testRevivedDirectoryIsUnlisted()
    {
        // D was tombstoned (e.g. after a 404 on its old path) and comes back under its new name
        FileInfo remote;
        remote.mkdir(QStringLiteral("A"));
        remote.mkdir(QStringLiteral("A/D"));
        remote.insert(QStringLiteral("A/D/d1"), 4_B);
        Space space(remote);
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("A/D")}));
        const QString dId = idOf(space.remote(), QStringLiteral("A/D"));
        const QString d1Id = idOf(space.remote(), QStringLiteral("A/D/d1"));
        QVERIFY(!space.store().item(dId)->childrenEtag.isNull());

        space.remote().rename(QStringLiteral("A/D"), QStringLiteral("A/E"));
        QCOMPARE(space.store().tombstoneSubtree(dId), 2);
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));

        // revived under its new name, but unlisted: the system enumerates it again instead of
        // trusting an empty listing, and the scan never treats it as listed
        const auto d = space.store().item(dId);
        QVERIFY(d);
        QCOMPARE(d->name, QStringLiteral("E"));
        QVERIFY(d->childrenEtag.isNull());
        QVERIFY(!space.store().item(d1Id));

        // a change inside it is not walked into (nobody listed it), the scan stays clean
        space.remote().insert(QStringLiteral("A/E/d2"), 1_B);
        space.requests.clear();
        QVERIFY(space.scan());
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A")}));
    }

    void testDirectoryChangedDuringTheWalkIsNotOverwritten()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString aId = idOf(space.remote(), QStringLiteral("A"));
        const QString lastRootEtag = space.lastRootEtag();
        const QString cChildrenEtag = space.row(QStringLiteral("C"))->childrenEtag;
        space.remote().setContents(QStringLiteral("A/a1"), 10_B);
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        // after the scan listed A, a remote add under A is stored by enumerateItems(A)
        space.onRequest = [&](const QString &path) {
            if (path != QStringLiteral("C")) {
                return;
            }
            space.onRequest = nullptr;
            space.remote().insert(QStringLiteral("A/new"), 3_B);
            const FileInfo *a = space.remote().find(QStringLiteral("A"));
            const FileInfo *added = space.remote().find(QStringLiteral("A/new"));
            StoredItem row;
            row.id = QString::fromUtf8(added->fileId);
            row.spaceId = spaceId;
            row.parentId = aId;
            row.name = QStringLiteral("new");
            row.size = 3;
            row.etag = QString::fromUtf8(added->etag);
            QVERIFY(space.store().upsert(row) > 0);
            // the rest of that listing: a1's edit
            auto a1 = *space.store().item(idOf(space.remote(), QStringLiteral("A/a1")));
            a1.size = 10;
            a1.etag = QString::fromUtf8(space.remote().find(QStringLiteral("A/a1"))->etag);
            QVERIFY(space.store().upsert(a1) > 0);
            QVERIFY(space.store().setChildrenEtag(aId, QString::fromUtf8(a->etag)));
        };
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QCOMPARE(propfindPaths(space.requests), QStringList({QString(), QStringLiteral("A"), QStringLiteral("C")}));

        // A's older listing was skipped whole: the newer row survives
        QVERIFY(space.row(QStringLiteral("A/new")));
        QCOMPARE(space.row(QStringLiteral("A"))->childrenEtag, QString::fromUtf8(space.remote().find(QStringLiteral("A"))->etag));
        // C's listing is applied
        QCOMPARE(space.row(QStringLiteral("C/c1"))->size, 10);
        // the pass is incomplete: no children_etag, no last_root_etag, another pass wanted
        QVERIFY(space.scanner().followUpNeeded());
        QCOMPARE(space.lastRootEtag(), lastRootEtag);
        QCOMPARE(space.row(QStringLiteral("C"))->childrenEtag, cChildrenEtag);

        space.requests.clear();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(!space.scanner().followUpNeeded());
        QVERIFY(space.row(QStringLiteral("A/new")));
        QCOMPARE(space.row(QStringLiteral("A/a1"))->size, 10);
        QCOMPARE(space.lastRootEtag(), QString::fromUtf8(space.remote().etag));
    }

    void testRowChangedDuringTheWalkIsNotOverwritten()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString a1Id = idOf(space.remote(), QStringLiteral("A/a1"));
        space.remote().setContents(QStringLiteral("A/a1"), 10_B);
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        // after the scan listed A, a1 changes again and fetchContents stores the newer version
        space.onRequest = [&](const QString &path) {
            if (path != QStringLiteral("C")) {
                return;
            }
            space.onRequest = nullptr;
            space.remote().setContents(QStringLiteral("A/a1"), 20_B);
            space.remote().find(QStringLiteral("A/a1"))->checksums = "SHA1:fetched";
            auto row = *space.store().item(a1Id);
            row.size = 20;
            row.etag = QString::fromUtf8(space.remote().find(QStringLiteral("A/a1"))->etag);
            row.checksum = "SHA1:fetched";
            QVERIFY(space.store().upsert(row) > 0);
        };
        const QByteArray anchor = space.store().currentAnchor();
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));

        const auto a1 = space.store().item(a1Id);
        QCOMPARE(a1->size, 20);
        QCOMPARE(a1->checksum, QByteArray("SHA1:fetched"));
        QVERIFY(space.scanner().followUpNeeded());
        // the other rows of A's listing were applied; a1 reported once, with its newer version
        const auto batch = space.store().changesSince(anchor, 100);
        QCOMPARE(idsOf(batch.updated).count(a1Id), 1);
        QCOMPARE(space.row(QStringLiteral("C/c1"))->size, 10);
    }

    void testRowChangedDuringTheWalkIsNotTombstoned()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString a2Id = idOf(space.remote(), QStringLiteral("A/a2"));
        space.remote().remove(QStringLiteral("A/a2"));
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        // after the scan listed A (without a2), a2's row is written again (here: pinned)
        space.onRequest = [&](const QString &path) {
            if (path != QStringLiteral("C")) {
                return;
            }
            space.onRequest = nullptr;
            QVERIFY(space.store().setPin(a2Id, PinState::AlwaysLocal) > 0);
        };
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.store().item(a2Id));
        QVERIFY(space.scanner().followUpNeeded());

        // the follow-up pass, with nothing changing meanwhile, deletes it
        QVERIFY(space.scan());
        QVERIFY(!space.scanner().followUpNeeded());
        QVERIFY(!space.store().item(a2Id));
    }

    void testDirectoryTombstonedDuringTheWalkGetsNoChildren()
    {
        Space space(FileInfo::A12_B12_C12_S12());
        QVERIFY(space.opened());
        QVERIFY(space.prepare({QStringLiteral("A"), QStringLiteral("C")}));
        const QString aId = idOf(space.remote(), QStringLiteral("A"));
        space.remote().insert(QStringLiteral("A/new"), 1_B);
        space.remote().setContents(QStringLiteral("C/c1"), 10_B);
        space.onRequest = [&](const QString &path) {
            if (path != QStringLiteral("C")) {
                return;
            }
            space.onRequest = nullptr;
            QVERIFY(space.store().tombstoneSubtree(aId) > 0);
        };
        QVERIFY(space.scan());
        QVERIFY2(!space.lastError, qPrintable(space.lastError.message));
        QVERIFY(space.scanner().followUpNeeded());
        // no rows under a tombstone, and A isn't revived by the stale root listing either
        QVERIFY(!space.store().item(idOf(space.remote(), QStringLiteral("A/new")), true));
        QVERIFY(!space.store().item(aId));

        // the follow-up revives A, unlisted
        QVERIFY(space.scan());
        QVERIFY(space.store().item(aId));
        QVERIFY(space.store().item(aId)->childrenEtag.isNull());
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
        // NFD and NFC of "\u00e9"
        QCOMPARE(clashKey(QStringLiteral("caf") + QStringLiteral("e\u0301")), clashKey(QStringLiteral("caf\u00e9")));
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

        DirectoryListing listing = listingOf(QStringLiteral("root"),
            {remoteItem(QStringLiteral("1"), QStringLiteral("Report.txt")), remoteItem(QStringLiteral("2"), QStringLiteral("report.txt")),
                remoteItem(QStringLiteral("3"), QStringLiteral("caf\u00e9")), remoteItem(QStringLiteral("4"), QStringLiteral("cafe\u0301")),
                remoteItem(QStringLiteral("5"), QStringLiteral("other"))});
        auto result = applyListings(&store, space, {listing}, ApplyOptions{});
        QVERIFY(result.ok);
        QVERIFY(result.changed);
        // the first of each clash in the server's order is kept
        QCOMPARE(result.withheld.value(QStringLiteral("root")), QStringList({QStringLiteral("report.txt"), QStringLiteral("cafe\u0301")}));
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
        result = applyListings(&store, space, {listing}, ApplyOptions{});
        QVERIFY(result.ok);
        QCOMPARE(result.withheld.value(QStringLiteral("root")), QStringList({QStringLiteral("report.txt")}));
        QVERIFY(store.item(QStringLiteral("1")));
        QVERIFY(!store.item(QStringLiteral("2"), true));
        // 3 is gone from the listing: tombstoned
        QVERIFY(!store.item(QStringLiteral("3")));

        // without a clash, nothing is withheld
        listing.children = {remoteItem(QStringLiteral("1"), QStringLiteral("Report.txt")), remoteItem(QStringLiteral("5"), QStringLiteral("other"))};
        result = applyListings(&store, space, {listing}, withLastRootEtag(QStringLiteral("root-etag")));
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
        const DirectoryListing listing = listingOf(QStringLiteral("root"), {remoteItem(QStringLiteral("1"), QStringLiteral("ok")), broken});
        const auto result = applyListings(&store, space, {listing}, withLastRootEtag(QStringLiteral("root-etag")));
        QVERIFY(!result.ok);
        QVERIFY(!store.item(QStringLiteral("1"), true));
        QCOMPARE(store.currentSeq(), seq);
        QVERIFY(store.space(spaceId)->lastRootEtag.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestRemoteChangeScanner)
#include "testremotechangescanner.moc"
