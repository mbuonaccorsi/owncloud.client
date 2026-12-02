// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "itemstore.h"

#include "fptypes.h"
#include "testutils.h"

#include <QtTest>

#include <memory>

using namespace OCC;
using namespace OCC::FileProvider;

namespace {

const QString spaceA = QStringLiteral("space-a");
const QString spaceB = QStringLiteral("space-b");

StoredItem makeItem(const QString &id, const QString &parentId, const QString &name, bool isDir = false, const QString &spaceId = spaceA)
{
    StoredItem item;
    item.id = id;
    item.spaceId = spaceId;
    item.parentId = parentId;
    item.name = name;
    item.isDir = isDir;
    item.size = isDir ? 0 : 10;
    item.mtime = 1700000000;
    item.etag = QStringLiteral("etag-") + id;
    item.perms = isDir ? QStringLiteral("DNVCK") : QStringLiteral("WDNV");
    return item;
}

/*
 * The tree most tests use, in space A:
 *   root (Space root, "Personal")
 *   ├── c.txt
 *   └── docs/
 *       ├── a.txt
 *       └── sub/
 *           └── b.txt
 */
QList<StoredItem> tree()
{
    return {
        makeItem(QStringLiteral("root"), rootContainerId(), QStringLiteral("Personal"), true),
        makeItem(QStringLiteral("c"), QStringLiteral("root"), QStringLiteral("c.txt")),
        makeItem(QStringLiteral("docs"), QStringLiteral("root"), QStringLiteral("docs"), true),
        makeItem(QStringLiteral("a"), QStringLiteral("docs"), QStringLiteral("a.txt")),
        makeItem(QStringLiteral("sub"), QStringLiteral("docs"), QStringLiteral("sub"), true),
        makeItem(QStringLiteral("b"), QStringLiteral("sub"), QStringLiteral("b.txt")),
    };
}

UploadRow makeUpload(const QString &spaceId, const QString &parentId, const QString &name)
{
    UploadRow row;
    row.spaceId = spaceId;
    row.parentId = parentId;
    row.name = name;
    row.size = 50 * 1000 * 1000;
    row.mtime = 1700000000;
    row.checksum = QByteArrayLiteral("SHA1:abc");
    row.uploadUrl = QUrl(QStringLiteral("https://cloud.example/data/") + name);
    row.offset = 1024;
    row.created = QDateTime::currentSecsSinceEpoch();
    row.expires = row.created + 7 * 24 * 3600;
    return row;
}

QStringList idsOf(const QList<StoredItem> &items)
{
    QStringList ids;
    for (const auto &item : items) {
        ids.append(item.id);
    }
    return ids;
}

QStringList sorted(QStringList list)
{
    list.sort();
    return list;
}

qint64 seqOf(const QByteArray &anchor)
{
    return anchor.mid(anchor.lastIndexOf('|') + 1).toLongLong();
}

/// Runs a statement on the database file behind the store's back.
QString rawQuery(const QString &path, const QByteArray &sql)
{
    SqlDatabase db;
    if (!db.openOrCreateReadWrite(path)) {
        return QStringLiteral("<open failed>");
    }
    SqlQuery query(db);
    if (query.prepare(sql, /*allow_failure=*/true) != 0) {
        return QStringLiteral("<prepare failed>");
    }
    if (!query.isSelect() && !query.isPragma()) {
        return query.exec() ? QString() : QStringLiteral("<exec failed>");
    }
    const auto next = query.next();
    return next.hasData ? query.stringValue(0) : QString();
}


/// A deterministic xorshift generator: the same seed gives the same sequence on every platform and Qt version.
class Rng
{
public:
    explicit Rng(quint64 seed)
        : _state(seed * 0x9E3779B97F4A7C15ull + 0x1234567ull)
    {
        for (int i = 0; i < 8; ++i) {
            next();
        }
    }
    quint64 next()
    {
        _state ^= _state << 13;
        _state ^= _state >> 7;
        _state ^= _state << 17;
        return _state;
    }
    int below(int n) { return static_cast<int>(next() % static_cast<quint64>(n)); }

private:
    quint64 _state;
};

/// What a client of the change feed holds: the wire-visible part of every item it knows.
QString project(const StoredItem &i)
{
    // a directory's etag, size and mtime are not wire-visible (itemstore.h)
    if (i.isDir) {
        return QStringLiteral("D|%1|%2|%3|%4|%5|%6").arg(i.name, i.parentId, i.perms).arg(i.shared).arg(static_cast<int>(i.pin)).arg(i.metaRev);
    }
    return QStringLiteral("F|%1|%2|%3|%4|%5|%6|%7|%8|%9|%10")
        .arg(i.name, i.parentId, i.perms, i.etag, QString::fromLatin1(i.checksum))
        .arg(i.size)
        .arg(i.mtime)
        .arg(i.shared)
        .arg(static_cast<int>(i.pin))
        .arg(i.metaRev);
}

QMap<QString, QString> projectAll(const QList<StoredItem> &items)
{
    QMap<QString, QString> out;
    for (const auto &item : items) {
        out.insert(item.id, project(item));
    }
    return out;
}

/** Applies a random series of store writes to a small tree in space A and mirrors them in a model.
 *
 * The model knows only parents and tombstones; the store is the thing under test.
 * Ids: "root" (Space root), directories d0..d5, files f00..f13.
 */
class RandomTree
{
public:
    RandomTree(ItemStore &store, quint64 seed)
        : _store(store)
        , _rng(seed)
    {
        for (int i = 0; i < 6; ++i) {
            _pool.append(QStringLiteral("d%1").arg(i));
        }
        for (int i = 0; i < 14; ++i) {
            _pool.append(QStringLiteral("f%1").arg(i, 2, 10, QLatin1Char('0')));
        }
        _parentOf.insert(QStringLiteral("root"), rootContainerId());
        _store.upsert(makeItem(QStringLiteral("root"), rootContainerId(), QStringLiteral("Personal"), true));
    }

    const QStringList &pool() const { return _pool; }
    Rng &rng() { return _rng; }

    QStringList liveIds() const
    {
        QStringList out;
        for (auto it = _parentOf.begin(); it != _parentOf.end(); ++it) {
            if (!_dead.contains(it.key())) {
                out.append(it.key());
            }
        }
        return out;
    }

    /// The live children of parentId according to the model, ordered by id.
    QStringList liveChildren(const QString &parentId) const
    {
        QStringList out;
        for (auto it = _parentOf.begin(); it != _parentOf.end(); ++it) {
            if (it.value() == parentId && !_dead.contains(it.key())) {
                out.append(it.key());
            }
        }
        return out;
    }

    /// The path the model expects, nullopt when the item or an ancestor is gone.
    std::optional<QString> expectedPath(const QString &id) const
    {
        QStringList parts;
        QString current = id;
        while (true) {
            if (!_parentOf.contains(current) || _dead.contains(current)) {
                return {};
            }
            if (_parentOf.value(current) == rootContainerId()) {
                return parts.join(QLatin1Char('/'));
            }
            parts.prepend(_names.value(current));
            current = _parentOf.value(current);
        }
    }

    /// One random write; the caller checks QTest::currentTestFailed().
    void step()
    {
        const int r = _rng.below(100);
        if (r < 45) {
            upsertOne();
        } else if (r < 55) {
            const QString id = pick();
            const qint64 seq = _store.tombstone(id);
            const bool live = isLive(id);
            QVERIFY2((live && seq > 0) || (!live && seq == 0), qPrintable(QStringLiteral("tombstone(%1) = %2").arg(id).arg(seq)));
            _dead.insert(id);
        } else if (r < 63) {
            const QString id = pick();
            const auto doomed = subtreeOf(id);
            int expected = 0;
            for (const auto &d : doomed) {
                if (_parentOf.contains(d) && !_dead.contains(d)) {
                    ++expected;
                    _dead.insert(d);
                }
            }
            const int count = _store.tombstoneSubtree(id);
            QVERIFY2(count == expected, qPrintable(QStringLiteral("tombstoneSubtree(%1) = %2, expected %3").arg(id).arg(count).arg(expected)));
        } else if (r < 73) {
            const QString id = pick();
            static const PinState pins[] = {PinState::Inherited, PinState::AlwaysLocal, PinState::OnlineOnly, PinState::Unspecified};
            const qint64 seq = _store.setPin(id, pins[_rng.below(4)]);
            QVERIFY2(seq >= 0 && (isLive(id) || seq == 0), qPrintable(QStringLiteral("setPin(%1) = %2").arg(id).arg(seq)));
        } else if (r < 78) {
            // not wire-visible
            const qint64 before = _store.currentSeq();
            _store.setChildrenEtag(pick(), QStringLiteral("ce%1").arg(++_counter));
            QCOMPARE(_store.currentSeq(), before);
        } else if (r < 83) {
            const qint64 before = _store.currentSeq();
            QSet<QString> ids;
            for (const auto &id : _pool) {
                if (_rng.below(3) == 0) {
                    ids.insert(id);
                }
            }
            QVERIFY(_store.setMaterialized(ids));
            QCOMPARE(_store.currentSeq(), before);
        } else {
            // the Space root: built from the existing row, only etag and perms change
            auto root = _store.item(QStringLiteral("root"));
            QVERIFY(root);
            root->etag = QStringLiteral("root-etag-%1").arg(++_counter);
            if (_rng.below(2) == 0) {
                root->perms = QStringLiteral("DNVCK") + QString::number(_counter % 3);
            }
            QVERIFY(_store.upsert(*root) >= 0);
            QCOMPARE(_store.item(QStringLiteral("root"))->name, QStringLiteral("Personal"));
        }
    }

private:
    bool isLive(const QString &id) const { return _parentOf.contains(id) && !_dead.contains(id); }
    QString pick() { return _pool.at(_rng.below(_pool.size())); }

    /// id and every row below it, tombstoned rows included.
    QStringList subtreeOf(const QString &id) const
    {
        QStringList out{id};
        for (int i = 0; i < out.size(); ++i) {
            for (auto it = _parentOf.begin(); it != _parentOf.end(); ++it) {
                if (it.value() == out.at(i) && !out.contains(it.key())) {
                    out.append(it.key());
                }
            }
        }
        return out;
    }

    void upsertOne()
    {
        const QString id = pick();
        const bool isDir = id.startsWith(QLatin1Char('d'));
        const auto existing = _store.item(id, /*includeDeleted=*/true);
        QCOMPARE(existing.has_value(), _parentOf.contains(id));
        StoredItem item = existing ? *existing : makeItem(id, QString(), QString(), isDir);

        // the parent: the root or a live directory outside the item's own subtree
        const auto below = subtreeOf(id);
        QStringList candidates{QStringLiteral("root")};
        for (const auto &d : _pool) {
            if (d.startsWith(QLatin1Char('d')) && isLive(d) && !below.contains(d)) {
                candidates.append(d);
            }
        }
        if (existing && candidates.contains(existing->parentId) && _rng.below(2) == 0) {
            item.parentId = existing->parentId;
        } else {
            item.parentId = candidates.at(_rng.below(candidates.size()));
        }
        switch (_rng.below(5)) {
        case 0:
            item.name = QStringLiteral("n%1").arg(++_counter);
            break;
        case 1:
            item.etag = QStringLiteral("e%1").arg(++_counter);
            item.size += 1;
            item.mtime += 1;
            break;
        case 2:
            item.perms = (_counter++ % 2) ? QStringLiteral("RW") : QStringLiteral("RWD");
            break;
        case 3:
            item.shared = !item.shared;
            break;
        default:
            break;
        }
        if (item.name.isEmpty()) {
            item.name = QStringLiteral("n%1").arg(++_counter);
        }
        QVERIFY2(_store.upsert(item) >= 0, qPrintable(id));
        _parentOf.insert(id, item.parentId);
        _names.insert(id, item.name);
        _dead.remove(id);
    }

    ItemStore &_store;
    Rng _rng;
    QStringList _pool;
    QMap<QString, QString> _parentOf;
    QMap<QString, QString> _names;
    QSet<QString> _dead;
    int _counter = 0;
};

/// The consumer of changesSince(): what the extension would hold after replaying the feed.
struct FeedClient
{
    QByteArray anchor;
    QMap<QString, QString> snapshot;

    /// Pulls up to maxPages pages; returns false (with the reason in why) on a protocol violation.
    bool pull(ItemStore &store, int limit, int maxPages, QString *why)
    {
        for (int page = 0; page < maxPages; ++page) {
            const auto batch = store.changesSince(anchor, limit);
            if (batch.expired) {
                *why = QStringLiteral("expired");
                return false;
            }
            if (batch.updated.size() + batch.deletedIds.size() > limit) {
                *why = QStringLiteral("page larger than limit");
                return false;
            }
            QSet<QString> seen;
            for (const auto &item : batch.updated) {
                if (seen.contains(item.id)) {
                    *why = QStringLiteral("duplicate in batch: ") + item.id;
                    return false;
                }
                seen.insert(item.id);
            }
            for (const auto &id : batch.deletedIds) {
                if (seen.contains(id)) {
                    *why = QStringLiteral("updated and deleted in one batch: ") + id;
                    return false;
                }
                seen.insert(id);
            }
            if (seqOf(batch.newAnchor) < seqOf(anchor)) {
                *why = QStringLiteral("anchor went backwards");
                return false;
            }
            if (!batch.moreComing && batch.newAnchor != store.currentAnchor()) {
                *why = QStringLiteral("a complete batch does not end at the current anchor");
                return false;
            }
            if (batch.moreComing && batch.newAnchor == anchor) {
                *why = QStringLiteral("no progress");
                return false;
            }
            for (const auto &item : batch.updated) {
                snapshot.insert(item.id, project(item));
            }
            for (const auto &id : batch.deletedIds) {
                snapshot.remove(id);
            }
            anchor = batch.newAnchor;
            if (!batch.moreComing) {
                return true;
            }
        }
        return true;
    }
};

}

class TestItemStore : public QObject
{
    Q_OBJECT

    std::unique_ptr<QTemporaryDir> _dir;
    std::unique_ptr<ItemStore> _store;

    QString dbPath() const { return _dir->path() + QStringLiteral("/fileprovider/account/items.db"); }

    /// Runs a PRAGMA on the store's own connection (per-connection pragmas such as max_page_count).
    qint64 pragma(const QByteArray &sql)
    {
        SqlQuery query(_store->_db);
        if (query.prepare(sql, /*allow_failure=*/true) != 0) {
            return -1;
        }
        const auto next = query.next();
        return next.hasData ? static_cast<qint64>(query.int64Value(0)) : 0;
    }

    /// Executes a statement on the store's own connection, inside its transaction if one is open.
    bool execOnStore(const QByteArray &sql)
    {
        SqlQuery query(_store->_db);
        return query.prepare(sql, /*allow_failure=*/true) == 0 && query.exec();
    }

    /// Upserts the tree, failing the test on error.
    void addTree()
    {
        for (const auto &item : tree()) {
            QVERIFY(_store->upsert(item) > 0);
        }
    }

private Q_SLOTS:
    void init()
    {
        _dir = std::make_unique<QTemporaryDir>(TestUtils::createTempDir());
        QVERIFY(_dir->isValid());
        _store = std::make_unique<ItemStore>();
        const auto opened = _store->open(dbPath());
        QVERIFY2(opened, opened ? "" : qPrintable(opened.error()));
    }

    void cleanup()
    {
        _store.reset();
        _dir.reset();
    }

    void testOpenCreatesAFreshStore()
    {
        QVERIFY(QFileInfo::exists(dbPath()));
        QVERIFY(_store->isFresh());
        QVERIFY(!QUuid::fromString(_store->storeUuid()).isNull());
        QCOMPARE(_store->currentAnchor(), _store->storeUuid().toUtf8() + "|0");
        QCOMPARE(_store->currentSeq(), 0);

        // the store sets its own pragmas; WAL persists in the file
        QCOMPARE(rawQuery(dbPath(), "PRAGMA journal_mode"), QStringLiteral("wal"));

        const QString uuid = _store->storeUuid();
        QVERIFY(_store->upsert(makeItem(QStringLiteral("a"), QStringLiteral("root"), QStringLiteral("a.txt"))) > 0);
        _store->close();
        QVERIFY(_store->storeUuid().isEmpty());

        QVERIFY(_store->open(dbPath()));
        QVERIFY(!_store->isFresh());
        QCOMPARE(_store->storeUuid(), uuid);
        QCOMPARE(_store->currentAnchor(), uuid.toUtf8() + "|1");
        QCOMPARE(_store->currentSeq(), 1);
        QVERIFY(_store->item(QStringLiteral("a")));
    }

    void testOpenFailsOnUnusablePath()
    {
        _store->close();
        QFile file(_dir->path() + QStringLiteral("/plain-file"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();

        const auto opened = _store->open(file.fileName() + QStringLiteral("/items.db"));
        QVERIFY(!opened);
        QVERIFY(!opened.error().isEmpty());
        QVERIFY(!_store->isFresh());

        // a closed store answers every call without crashing
        const auto item = makeItem(QStringLiteral("a"), QStringLiteral("root"), QStringLiteral("a.txt"));
        QCOMPARE(_store->upsert(item), -1);
        QCOMPARE(_store->tombstone(QStringLiteral("a")), -1);
        QCOMPARE(_store->tombstoneSubtree(QStringLiteral("a")), -1);
        QCOMPARE(_store->setPin(QStringLiteral("a"), PinState::AlwaysLocal), -1);
        QVERIFY(!_store->setChildrenEtag(QStringLiteral("a"), QStringLiteral("e")));
        QVERIFY(!_store->setMaterialized({QStringLiteral("a")}));
        QCOMPARE(_store->pruneTombstones(10), -1);
        QVERIFY(!_store->item(QStringLiteral("a")));
        QVERIFY(_store->children(QStringLiteral("root"), QString(), -1).isEmpty());
        QVERIFY(_store->workingSet(QString(), -1).isEmpty());
        QVERIFY(_store->currentAnchor().isEmpty());
        QCOMPARE(_store->currentSeq(), -1);
        QVERIFY(_store->changesSince("x|0", 10).expired);
        QVERIFY(!_store->relativePath(QStringLiteral("a")));
        QVERIFY(_store->spaceIdFor(QStringLiteral("a")).isEmpty());
        const auto availability = _store->subtreeAvailability(QStringLiteral("a"));
        QVERIFY(!availability);
        QCOMPARE(availability.error(), Vfs::AvailabilityError::DbError);
        QVERIFY(!_store->upsertSpace(SpaceRow{spaceA, QStringLiteral("root"), {}, QStringLiteral("Personal"), {}}));
        QVERIFY(_store->spaces().isEmpty());
        ItemStore::Transaction transaction(*_store);
        QVERIFY(!transaction.commit());
    }

    // ruling 3 (W1-C review): a newer schema starts over
    void testNewerSchemaVersionStartsFresh()
    {
        addTree();
        const QString oldUuid = _store->storeUuid();
        _store->close();
        QCOMPARE(rawQuery(dbPath(), "UPDATE meta SET schema_version = 99"), QString());

        const auto opened = _store->open(dbPath());
        QVERIFY2(opened, opened ? "" : qPrintable(opened.error()));
        QVERIFY(_store->isFresh());
        QVERIFY(_store->storeUuid() != oldUuid);
        QCOMPARE(_store->currentSeq(), 0);
        QVERIFY(!_store->item(QStringLiteral("a")));
        QCOMPARE(rawQuery(dbPath(), "SELECT schema_version FROM meta"), QStringLiteral("2"));
    }

    // the v2 schema as written by a later version (v3) is not migrated back: the store starts over, uploads included
    void testV3StoreOpenedByThisBuildStartsFresh()
    {
        addTree();
        QVERIFY(_store->saveUpload(makeUpload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin"))));
        const QString oldUuid = _store->storeUuid();
        _store->close();
        QCOMPARE(rawQuery(dbPath(), "UPDATE meta SET schema_version = 3"), QString());
        // a later version may have added columns and tables
        QCOMPARE(rawQuery(dbPath(), "ALTER TABLE uploads ADD COLUMN later TEXT"), QString());
        QCOMPARE(rawQuery(dbPath(), "CREATE TABLE later_table (x TEXT)"), QString());

        const auto opened = _store->open(dbPath());
        QVERIFY2(opened, opened ? "" : qPrintable(opened.error()));
        QVERIFY(_store->isFresh());
        QVERIFY(_store->storeUuid() != oldUuid);
        QVERIFY(!_store->item(QStringLiteral("a")));
        QVERIFY(!_store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin")));
        QCOMPARE(rawQuery(dbPath(), "SELECT schema_version FROM meta"), QStringLiteral("2"));
        QCOMPARE(rawQuery(dbPath(), "SELECT COUNT(*) FROM sqlite_master WHERE name = 'later_table'"), QStringLiteral("0"));
        QVERIFY(_store->saveUpload(makeUpload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin"))));
    }

    // v1 → v2 in place: the uploads table is added; uuid, sequence numbers, items and Spaces stay
    void testMigratesV1InPlace()
    {
        addTree();
        QVERIFY(_store->upsertSpace(SpaceRow{spaceA, QStringLiteral("root"), QUrl(QStringLiteral("https://cloud.example/dav/spaces/a")),
            QStringLiteral("Personal"), QStringLiteral("e1")}));
        QVERIFY(_store->setPin(QStringLiteral("a"), PinState::AlwaysLocal) > 0);
        const QString uuid = _store->storeUuid();
        const QByteArray anchor = _store->currentAnchor();
        const auto before = _store->workingSet(QString(), -1);
        _store->close();
        // exactly the v1 schema: v2 only added the uploads table
        QCOMPARE(rawQuery(dbPath(), "DROP TABLE uploads"), QString());
        QCOMPARE(rawQuery(dbPath(), "UPDATE meta SET schema_version = 1"), QString());
        QCOMPARE(rawQuery(dbPath(), "SELECT COUNT(*) FROM sqlite_master WHERE name = 'uploads'"), QStringLiteral("0"));

        const auto opened = _store->open(dbPath());
        QVERIFY2(opened, opened ? "" : qPrintable(opened.error()));
        QVERIFY(!_store->isFresh());
        QCOMPARE(_store->storeUuid(), uuid);
        QCOMPARE(_store->currentAnchor(), anchor);
        QCOMPARE(rawQuery(dbPath(), "SELECT schema_version FROM meta"), QStringLiteral("2"));
        const auto after = _store->workingSet(QString(), -1);
        QCOMPARE(idsOf(after), idsOf(before));
        QCOMPARE(_store->item(QStringLiteral("a"))->pin, PinState::AlwaysLocal);
        QCOMPARE(_store->space(spaceA)->lastRootEtag, QStringLiteral("e1"));
        QVERIFY(!_store->changesSince(anchor, 10).expired);

        // the new table works, and survives the next open unchanged
        const auto upload = makeUpload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin"));
        QVERIFY(_store->saveUpload(upload));
        _store->close();
        QVERIFY(_store->open(dbPath()));
        QVERIFY(!_store->isFresh());
        QCOMPARE(_store->storeUuid(), uuid);
        QVERIFY(_store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin")));
    }

    // A store written by the merged tip (b2eb49f54: schema v1, before the uploads table), as `sqlite3 .dump` printed it: written by
    // that build's own ItemStore (four items of which one tombstone and one pinned, a Space, change_seq up to 6), not simulated by dropping
    // the table of a v2 store.
    void testMigratesAStoreWrittenByTheMergedTip()
    {
        static const QByteArray v1Dump[] = {
            "CREATE TABLE meta (store_uuid TEXT NOT NULL,next_seq INTEGER NOT NULL,schema_version INTEGER NOT NULL,pruned_seq INTEGER NOT NULL DEFAULT 0)",
            "INSERT INTO meta VALUES('dde4099a-e4df-45de-a72b-d93ed9a88c35',7,1,0)",
            "CREATE TABLE items (id TEXT PRIMARY KEY NOT NULL,space_id TEXT,parent_id TEXT,name TEXT,is_dir INTEGER NOT NULL DEFAULT 0,size INTEGER NOT NULL "
            "DEFAULT 0,mtime INTEGER NOT NULL DEFAULT 0,etag TEXT,checksum TEXT,perms TEXT,shared INTEGER NOT NULL DEFAULT 0,children_etag TEXT,materialized "
            "INTEGER NOT NULL DEFAULT 0,pin INTEGER NOT NULL DEFAULT 0,meta_rev INTEGER NOT NULL DEFAULT 0,change_seq INTEGER NOT NULL DEFAULT 0,deleted "
            "INTEGER NOT NULL DEFAULT 0)",
            "INSERT INTO items VALUES('root','space','rootContainer','Personal',1,0,0,'e-root','','RDNVCK',0,NULL,0,0,0,1,0)",
            "INSERT INTO items VALUES('docs','space','root','docs',1,0,0,'e-docs','','RDNVCK',0,NULL,0,0,0,2,0)",
            "INSERT INTO items VALUES('big','space','docs','big.bin',0,123456,1700000000,'e-big','SHA1:abc','RDNVW',0,NULL,0,1,1,5,0)",
            "INSERT INTO items VALUES('gone','space','docs','gone.txt',0,123456,1700000000,'e-big','SHA1:abc','RDNVW',0,NULL,0,0,0,6,1)",
            "CREATE TABLE spaces (space_id TEXT PRIMARY KEY NOT NULL,root_item_id TEXT,dav_url TEXT,folder_name TEXT,last_root_etag TEXT)",
            "INSERT INTO spaces VALUES('space','root','https://cloud.example/dav/spaces/space','Personal','e-root')",
            "CREATE INDEX items_parent_name ON items (parent_id, name)",
            "CREATE INDEX items_parent_id ON items (parent_id, id)",
            "CREATE INDEX items_change_seq ON items (change_seq)",
            "CREATE INDEX items_space ON items (space_id)",
        };
        const QString uuid = QStringLiteral("dde4099a-e4df-45de-a72b-d93ed9a88c35");
        // the schema a fresh store of this build has, to compare the migrated one with
        const auto schemaOf = [this] { return rawQuery(dbPath(), "SELECT group_concat(sql, ';') FROM (SELECT sql FROM sqlite_master ORDER BY name)"); };
        const QString fresh = schemaOf();
        _store->close();
        for (const char *suffix : {"", "-wal", "-shm"}) {
            QFile::remove(dbPath() + QLatin1String(suffix));
        }
        for (const auto &sql : v1Dump) {
            QCOMPARE(rawQuery(dbPath(), sql), QString());
        }
        QCOMPARE(rawQuery(dbPath(), "SELECT COUNT(*) FROM sqlite_master WHERE name = 'uploads'"), QStringLiteral("0"));

        const auto opened = _store->open(dbPath());
        QVERIFY2(opened, opened ? "" : qPrintable(opened.error()));
        QVERIFY(!_store->isFresh());
        QCOMPARE(_store->storeUuid(), uuid);
        // nothing wire-visible changed: the sequence goes on from where the old build left it
        QCOMPARE(_store->currentSeq(), 6);
        QCOMPARE(_store->currentAnchor(), uuid.toUtf8() + "|6");
        QVERIFY(!_store->changesSince(uuid.toUtf8() + "|2", 10).expired);
        QCOMPARE(rawQuery(dbPath(), "SELECT schema_version FROM meta"), QStringLiteral("2"));

        const auto big = _store->item(QStringLiteral("big"));
        QVERIFY(big);
        QCOMPARE(big->size, 123456);
        QCOMPARE(big->mtime, 1700000000);
        QCOMPARE(big->checksum, QByteArrayLiteral("SHA1:abc"));
        QCOMPARE(big->pin, PinState::AlwaysLocal);
        QCOMPARE(big->changeSeq, 5);
        QVERIFY(!_store->item(QStringLiteral("gone")));
        const auto gone = _store->item(QStringLiteral("gone"), /*includeDeleted=*/true);
        QVERIFY(gone && gone->deleted);
        const auto space = _store->space(QStringLiteral("space"));
        QVERIFY(space);
        QCOMPARE(space->lastRootEtag, QStringLiteral("e-root"));
        QCOMPARE(space->davUrl.toString(), QStringLiteral("https://cloud.example/dav/spaces/space"));
        QCOMPARE(_store->childByName(QStringLiteral("docs"), QStringLiteral("big.bin"))->id, QStringLiteral("big"));

        // the schema is the one a fresh store has: the migration and createSchema() agree
        QCOMPARE(schemaOf(), fresh);

        // the new table works, a new change takes the next number, and the next open changes nothing
        auto upload = makeUpload(QStringLiteral("space"), QStringLiteral("docs"), QStringLiteral("big.bin"));
        QVERIFY(_store->saveUpload(upload));
        StoredItem item = makeItem(QStringLiteral("new"), QStringLiteral("docs"), QStringLiteral("new.txt"), false, QStringLiteral("space"));
        QCOMPARE(_store->upsert(item), 7);
        _store->close();
        QVERIFY(_store->open(dbPath()));
        QVERIFY(!_store->isFresh());
        QCOMPARE(_store->storeUuid(), uuid);
        QCOMPARE(_store->currentSeq(), 7);
        QVERIFY(_store->upload(QStringLiteral("space"), QStringLiteral("docs"), QStringLiteral("big.bin")));
        QCOMPARE(schemaOf(), fresh);
    }

    // a migration that fails is an error that deletes nothing and leaves the version alone
    void testFailedMigrationDeletesNothing()
    {
        addTree();
        _store->close();
        QCOMPARE(rawQuery(dbPath(), "DROP TABLE uploads"), QString());
        // the migration's CREATE TABLE fails on this
        QCOMPARE(rawQuery(dbPath(), "CREATE TABLE uploads (x TEXT)"), QString());
        QCOMPARE(rawQuery(dbPath(), "UPDATE meta SET schema_version = 1"), QString());

        const auto opened = _store->open(dbPath());
        QVERIFY(!opened);
        QVERIFY(opened.error().contains(QLatin1String("migrate")));
        QCOMPARE(rawQuery(dbPath(), "SELECT schema_version FROM meta"), QStringLiteral("1"));
        QCOMPARE(rawQuery(dbPath(), "SELECT COUNT(*) FROM items"), QString::number(tree().size()));
    }

    void testUnreadableMetaStartsFresh_data()
    {
        QTest::addColumn<QByteArray>("sql");
        QTest::newRow("no meta row") << QByteArrayLiteral("DELETE FROM meta");
        QTest::newRow("empty store uuid") << QByteArrayLiteral("UPDATE meta SET store_uuid = ''");
        QTest::newRow("schema version 0") << QByteArrayLiteral("UPDATE meta SET schema_version = 0");
        QTest::newRow("missing columns") << QByteArrayLiteral("ALTER TABLE meta DROP COLUMN schema_version");
    }

    void testUnreadableMetaStartsFresh()
    {
        QFETCH(QByteArray, sql);
        addTree();
        const QString oldUuid = _store->storeUuid();
        _store->close();
        QCOMPARE(rawQuery(dbPath(), sql), QString());

        const auto opened = _store->open(dbPath());
        QVERIFY2(opened, opened ? "" : qPrintable(opened.error()));
        QVERIFY(_store->isFresh());
        QVERIFY(_store->storeUuid() != oldUuid);
        QVERIFY(!_store->item(QStringLiteral("a")));
    }

    /*
     * Only the "cannot create the directory" failure is tested. The other "error,
     * delete nothing" path, MetaState::Error (the meta read fails with busy or I/O),
     * is not reachable from a test: open() reads the file three times before it
     * (SqlDatabase's quick_check, then sqlite_master), so a lock or I/O error fails
     * one of those first, and a busy database is retried for minutes (5 s busy
     * timeout, up to 20 tries per statement in SqlQuery) before it fails at all.
     */
    void testFailedOpenDeletesNothing()
    {
        addTree();
        _store->close();
        // the directory can't be created: an error, and the store elsewhere is untouched
        QFile blocker(_dir->path() + QStringLiteral("/blocker"));
        QVERIFY(blocker.open(QIODevice::WriteOnly));
        blocker.close();
        QVERIFY(!_store->open(blocker.fileName() + QStringLiteral("/sub/items.db")));
        QVERIFY(QFileInfo::exists(blocker.fileName()));

        QVERIFY(_store->open(dbPath()));
        QVERIFY(!_store->isFresh());
        QVERIFY(_store->item(QStringLiteral("a")));
    }

    void testSequenceNumbersStrictlyIncrease()
    {
        QList<qint64> seqs;
        for (const auto &item : tree()) {
            seqs.append(_store->upsert(item));
        }
        auto renamed = makeItem(QStringLiteral("a"), QStringLiteral("docs"), QStringLiteral("renamed.txt"));
        seqs.append(_store->upsert(renamed));
        seqs.append(_store->setPin(QStringLiteral("c"), PinState::AlwaysLocal));
        seqs.append(_store->tombstone(QStringLiteral("c")));
        seqs.append(_store->upsert(makeItem(QStringLiteral("c"), QStringLiteral("root"), QStringLiteral("c.txt"))));

        QCOMPARE(seqs.first(), 1);
        for (int i = 1; i < seqs.size(); ++i) {
            QVERIFY2(seqs[i] > seqs[i - 1], qPrintable(QStringLiteral("seq %1 after %2").arg(seqs[i]).arg(seqs[i - 1])));
        }
        const QByteArray anchor = _store->currentAnchor();
        QCOMPARE(seqOf(anchor), seqs.last());
        QVERIFY(anchor.startsWith(QByteArray(_store->storeUuid().toUtf8() + '|')));

        // tombstoneSubtree takes one seq per row, after the last one
        QCOMPARE(_store->tombstoneSubtree(QStringLiteral("docs")), 4);
        QCOMPARE(seqOf(_store->currentAnchor()), seqs.last() + 4);
    }

    void testUpsertWithoutChangeTakesNoSeq()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();

        auto a = makeItem(QStringLiteral("a"), QStringLiteral("docs"), QStringLiteral("a.txt"));
        QCOMPARE(_store->upsert(a), 0);

        // the local columns of the argument are ignored
        a.childrenEtag = QStringLiteral("ignored");
        a.materialized = true;
        a.pin = PinState::AlwaysLocal;
        a.metaRev = 7;
        a.changeSeq = 99;
        a.deleted = true;
        QCOMPARE(_store->upsert(a), 0);
        QCOMPARE(_store->currentAnchor(), anchor);

        const auto stored = _store->item(QStringLiteral("a"));
        QVERIFY(stored);
        QVERIFY(stored->childrenEtag.isNull());
        QVERIFY(!stored->materialized);
        QCOMPARE(stored->pin, PinState::Inherited);
        QCOMPARE(stored->metaRev, 0);
        QCOMPARE(stored->changeSeq, 4);
        QVERIFY(!stored->deleted);

        const auto batch = _store->changesSince(anchor, 100);
        QVERIFY(!batch.expired);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(batch.newAnchor, anchor);
    }

    void testServerColumnIsWireVisible_data()
    {
        QTest::addColumn<int>("column");
        QTest::newRow("spaceId") << 0;
        QTest::newRow("parentId") << 1;
        QTest::newRow("name") << 2;
        QTest::newRow("isDir") << 3;
        QTest::newRow("size") << 4;
        QTest::newRow("mtime") << 5;
        QTest::newRow("file etag") << 6;
        QTest::newRow("checksum") << 7;
        QTest::newRow("perms") << 8;
        QTest::newRow("shared") << 9;
    }

    void testServerColumnIsWireVisible()
    {
        QFETCH(int, column);
        auto item = makeItem(QStringLiteral("a"), QStringLiteral("docs"), QStringLiteral("a.txt"));
        const qint64 first = _store->upsert(item);
        QVERIFY(first > 0);

        switch (column) {
        case 0: item.spaceId = spaceB; break;
        case 1: item.parentId = QStringLiteral("sub"); break;
        case 2: item.name = QStringLiteral("b.txt"); break;
        case 3: item.isDir = true; break;
        case 4: item.size = 11; break;
        case 5: item.mtime += 1; break;
        case 6: item.etag = QStringLiteral("etag-2"); break;
        case 7: item.checksum = QByteArrayLiteral("SHA1:abc"); break;
        case 8: item.perms = QStringLiteral("R"); break;
        case 9: item.shared = true; break;
        }
        const qint64 second = _store->upsert(item);
        QCOMPARE(second, first + 1);

        const auto stored = _store->item(QStringLiteral("a"));
        QVERIFY(stored);
        QCOMPARE(stored->spaceId, item.spaceId);
        QCOMPARE(stored->parentId, item.parentId);
        QCOMPARE(stored->name, item.name);
        QCOMPARE(stored->isDir, item.isDir);
        QCOMPARE(stored->size, item.size);
        QCOMPARE(stored->mtime, item.mtime);
        QCOMPARE(stored->etag, item.etag);
        QCOMPARE(stored->checksum, item.checksum);
        QCOMPARE(stored->perms, item.perms);
        QCOMPARE(stored->shared, item.shared);
        QCOMPARE(stored->changeSeq, second);
    }

    // review ruling 3: a directory's etag alone is not wire-visible
    void testDirectoryEtagOnlyChangeIsStoredWithoutSeq()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();

        // etag, size and mtime together: stored, no seq (W1-C review ruling 2)
        auto docs = makeItem(QStringLiteral("docs"), QStringLiteral("root"), QStringLiteral("docs"), true);
        docs.etag = QStringLiteral("etag-docs-2");
        docs.size = 4096;
        docs.mtime += 60;
        QCOMPARE(_store->upsert(docs), 0);
        const auto storedDocs = _store->item(QStringLiteral("docs"));
        QCOMPARE(storedDocs->etag, QStringLiteral("etag-docs-2"));
        QCOMPARE(storedDocs->size, 4096);
        QCOMPARE(storedDocs->mtime, docs.mtime);
        QCOMPARE(storedDocs->changeSeq, 3);
        QCOMPARE(_store->currentAnchor(), anchor);

        // the same for the Space root, whose etag changes with everything below it
        auto root = makeItem(QStringLiteral("root"), rootContainerId(), QStringLiteral("Personal"), true);
        root.etag = QStringLiteral("etag-root-2");
        root.size = 99999;
        QCOMPARE(_store->upsert(root), 0);
        QCOMPARE(_store->item(QStringLiteral("root"))->etag, QStringLiteral("etag-root-2"));

        auto batch = _store->changesSince(anchor, 100);
        QVERIFY(!batch.expired);
        QVERIFY(batch.updated.isEmpty());
        QCOMPARE(batch.newAnchor, anchor);

        // the etag together with another column is a change
        docs.etag = QStringLiteral("etag-docs-3");
        docs.perms = QStringLiteral("R");
        const qint64 seq = _store->upsert(docs);
        QCOMPARE(seq, seqOf(anchor) + 1);
        QCOMPARE(_store->item(QStringLiteral("docs"))->etag, QStringLiteral("etag-docs-3"));

        // a file's etag alone is a change
        auto a = makeItem(QStringLiteral("a"), QStringLiteral("docs"), QStringLiteral("a.txt"));
        a.etag = QStringLiteral("etag-a-2");
        QCOMPARE(_store->upsert(a), seq + 1);

        // reviving a tombstoned directory is a change even if only its etag differs
        QVERIFY(_store->tombstone(QStringLiteral("sub")) > 0);
        auto sub = makeItem(QStringLiteral("sub"), QStringLiteral("docs"), QStringLiteral("sub"), true);
        sub.etag = QStringLiteral("etag-sub-2");
        QVERIFY(_store->upsert(sub) > 0);
        QVERIFY(!_store->item(QStringLiteral("sub"))->deleted);
    }

    void testDirectoryColumnWireVisibility_data()
    {
        QTest::addColumn<int>("column");
        QTest::addColumn<bool>("visible");
        QTest::newRow("name") << 0 << true;
        QTest::newRow("parentId") << 1 << true;
        QTest::newRow("perms") << 2 << true;
        QTest::newRow("shared") << 3 << true;
        QTest::newRow("type") << 4 << true;
        QTest::newRow("etag") << 5 << false;
        QTest::newRow("size") << 6 << false;
        QTest::newRow("mtime") << 7 << false;
    }

    // W1-C review ruling 2
    void testDirectoryColumnWireVisibility()
    {
        QFETCH(int, column);
        QFETCH(bool, visible);
        auto dir = makeItem(QStringLiteral("d"), QStringLiteral("root"), QStringLiteral("d"), true);
        const qint64 first = _store->upsert(dir);
        QVERIFY(first > 0);

        switch (column) {
        case 0: dir.name = QStringLiteral("renamed"); break;
        case 1: dir.parentId = QStringLiteral("other"); break;
        case 2: dir.perms = QStringLiteral("R"); break;
        case 3: dir.shared = true; break;
        case 4: dir.isDir = false; break;
        case 5: dir.etag = QStringLiteral("etag-2"); break;
        case 6: dir.size = 1234; break;
        case 7: dir.mtime += 1; break;
        }
        QCOMPARE(_store->upsert(dir), visible ? first + 1 : 0);
        // stored either way
        const auto stored = _store->item(QStringLiteral("d"));
        QCOMPARE(stored->name, dir.name);
        QCOMPARE(stored->parentId, dir.parentId);
        QCOMPARE(stored->perms, dir.perms);
        QCOMPARE(stored->shared, dir.shared);
        QCOMPARE(stored->isDir, dir.isDir);
        QCOMPARE(stored->etag, dir.etag);
        QCOMPARE(stored->size, dir.size);
        QCOMPARE(stored->mtime, dir.mtime);
        QCOMPARE(stored->changeSeq, visible ? first + 1 : first);
    }

    // W1-C review ruling 2: a scan updating every ancestor yields one event
    void testFileChangeUnderNestedListedDirectoriesIsOneEvent()
    {
        addTree();
        for (const auto &id : {QStringLiteral("root"), QStringLiteral("docs"), QStringLiteral("sub")}) {
            QVERIFY(_store->setChildrenEtag(id, QStringLiteral("etag-") + id));
        }
        const QByteArray anchor = _store->currentAnchor();

        ItemStore::Transaction transaction(*_store);
        const auto dirs = tree();
        for (const auto &original : dirs) {
            if (!original.isDir) {
                continue;
            }
            auto dir = original;
            dir.etag += QStringLiteral("-2");
            dir.size += 10;
            dir.mtime += 10;
            QCOMPARE(_store->upsert(dir), 0);
        }
        auto b = makeItem(QStringLiteral("b"), QStringLiteral("sub"), QStringLiteral("b.txt"));
        b.etag = QStringLiteral("etag-b-2");
        b.size = 11;
        QCOMPARE(_store->upsert(b), seqOf(anchor) + 1);
        QVERIFY(transaction.commit());

        const auto batch = _store->changesSince(anchor, 100);
        QVERIFY(!batch.expired);
        QCOMPARE(idsOf(batch.updated), QStringList{QStringLiteral("b")});
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(_store->item(QStringLiteral("docs"))->etag, QStringLiteral("etag-docs-2"));
    }

    void testUpsertKeepsLocalColumns()
    {
        addTree();
        QVERIFY(_store->setChildrenEtag(QStringLiteral("docs"), QStringLiteral("listed-at")));
        QVERIFY(_store->setMaterialized({QStringLiteral("docs")}));
        QVERIFY(_store->setPin(QStringLiteral("docs"), PinState::AlwaysLocal) > 0);

        auto docs = makeItem(QStringLiteral("docs"), QStringLiteral("root"), QStringLiteral("Documents"), true);
        QVERIFY(_store->upsert(docs) > 0);

        const auto stored = _store->item(QStringLiteral("docs"));
        QVERIFY(stored);
        QCOMPARE(stored->name, QStringLiteral("Documents"));
        QCOMPARE(stored->childrenEtag, QStringLiteral("listed-at"));
        QVERIFY(stored->materialized);
        QCOMPARE(stored->pin, PinState::AlwaysLocal);
        QCOMPARE(stored->metaRev, 1);
    }

    void testChangesSincePagingAndMoreComing()
    {
        const QByteArray start = _store->currentAnchor();
        for (int i = 1; i <= 5; ++i) {
            QCOMPARE(_store->upsert(makeItem(QStringLiteral("i%1").arg(i), QStringLiteral("root"), QStringLiteral("f%1").arg(i))), i);
        }
        // i2 changes again: it moves to the end and is reported once
        QCOMPARE(_store->upsert(makeItem(QStringLiteral("i2"), QStringLiteral("root"), QStringLiteral("f2-renamed"))), 6);

        auto batch = _store->changesSince(start, 2);
        QVERIFY(!batch.expired);
        QCOMPARE(idsOf(batch.updated), (QStringList{QStringLiteral("i1"), QStringLiteral("i3")}));
        QVERIFY(batch.moreComing);
        QCOMPARE(seqOf(batch.newAnchor), 3);

        batch = _store->changesSince(batch.newAnchor, 2);
        QCOMPARE(idsOf(batch.updated), (QStringList{QStringLiteral("i4"), QStringLiteral("i5")}));
        QVERIFY(batch.moreComing);
        QCOMPARE(seqOf(batch.newAnchor), 5);

        batch = _store->changesSince(batch.newAnchor, 2);
        QCOMPARE(idsOf(batch.updated), QStringList{QStringLiteral("i2")});
        QCOMPARE(batch.updated.first().name, QStringLiteral("f2-renamed"));
        QVERIFY(!batch.moreComing);
        QCOMPARE(batch.newAnchor, _store->currentAnchor());

        batch = _store->changesSince(batch.newAnchor, 2);
        QVERIFY(!batch.expired);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());
        QVERIFY(!batch.moreComing);
        QCOMPARE(batch.newAnchor, _store->currentAnchor());

        // exactly limit rows left: no more coming
        batch = _store->changesSince(start, 5);
        QCOMPARE(batch.updated.size(), 5);
        QVERIFY(!batch.moreComing);
        QCOMPARE(batch.newAnchor, _store->currentAnchor());

        // a non-positive limit still returns a page
        batch = _store->changesSince(start, 0);
        QCOMPARE(batch.updated.size(), 5);
    }

    void testNewAnchorOfCompleteBatchIsCurrentAnchor()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();
        QVERIFY(_store->tombstone(QStringLiteral("c")) > 0);
        // the last seq taken belongs to a pruned tombstone: no row carries it any more
        QCOMPARE(_store->pruneTombstones(seqOf(_store->currentAnchor()) + 1), 1);

        const auto batch = _store->changesSince(_store->currentAnchor(), 10);
        QVERIFY(!batch.expired);
        QCOMPARE(batch.newAnchor, _store->currentAnchor());
        QVERIFY(_store->changesSince(anchor, 10).expired);
    }

    // review ruling 3: changesSince covers the working set, all containers and Spaces at once
    void testChangesSinceCoversTheWholeWorkingSet()
    {
        addTree();
        QVERIFY(_store->upsert(makeItem(QStringLiteral("rootB"), rootContainerId(), QStringLiteral("Project"), true, spaceB)) > 0);
        QVERIFY(_store->upsert(makeItem(QStringLiteral("x"), QStringLiteral("rootB"), QStringLiteral("x.txt"), false, spaceB)) > 0);
        const QByteArray anchor = _store->currentAnchor();

        QVERIFY(_store->upsert(makeItem(QStringLiteral("new"), QStringLiteral("sub"), QStringLiteral("new.txt"))) > 0);
        QVERIFY(_store->upsert(makeItem(QStringLiteral("y"), QStringLiteral("rootB"), QStringLiteral("y.txt"), false, spaceB)) > 0);
        QVERIFY(_store->setPin(QStringLiteral("c"), PinState::AlwaysLocal) > 0);
        QVERIFY(_store->tombstone(QStringLiteral("x")) > 0);
        QVERIFY(_store->tombstone(QStringLiteral("a")) > 0);

        const auto batch = _store->changesSince(anchor, 100);
        QVERIFY(!batch.expired);
        QCOMPARE(idsOf(batch.updated), (QStringList{QStringLiteral("new"), QStringLiteral("y"), QStringLiteral("c")}));
        QCOMPARE(batch.deletedIds, (QStringList{QStringLiteral("x"), QStringLiteral("a")}));
        QCOMPARE(batch.updated.at(2).pin, PinState::AlwaysLocal);
        QVERIFY(!batch.moreComing);
    }

    void testMoveIsOneUpdate()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();

        // a file moves and is renamed
        QVERIFY(_store->upsert(makeItem(QStringLiteral("a"), QStringLiteral("sub"), QStringLiteral("moved.txt"))) > 0);
        auto batch = _store->changesSince(anchor, 100);
        QCOMPARE(idsOf(batch.updated), QStringList{QStringLiteral("a")});
        QCOMPARE(batch.updated.first().parentId, QStringLiteral("sub"));
        QVERIFY(batch.deletedIds.isEmpty());
        QVERIFY(!idsOf(_store->children(QStringLiteral("docs"), QString(), -1)).contains(QStringLiteral("a")));
        QVERIFY(idsOf(_store->children(QStringLiteral("sub"), QString(), -1)).contains(QStringLiteral("a")));
        QCOMPARE(_store->relativePath(QStringLiteral("a")), QStringLiteral("docs/sub/moved.txt"));

        // a directory moves: one change, and the paths below it follow
        const QByteArray anchor2 = _store->currentAnchor();
        QVERIFY(_store->upsert(makeItem(QStringLiteral("sub"), QStringLiteral("root"), QStringLiteral("sub"), true)) > 0);
        batch = _store->changesSince(anchor2, 100);
        QCOMPARE(idsOf(batch.updated), QStringList{QStringLiteral("sub")});
        QVERIFY(batch.deletedIds.isEmpty());
        QCOMPARE(_store->relativePath(QStringLiteral("b")), QStringLiteral("sub/b.txt"));
        QCOMPARE(_store->relativePath(QStringLiteral("a")), QStringLiteral("sub/moved.txt"));
    }

    void testTombstone()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();

        const qint64 seq = _store->tombstone(QStringLiteral("c"));
        QCOMPARE(seq, seqOf(anchor) + 1);
        QVERIFY(!_store->item(QStringLiteral("c")));
        const auto tombstone = _store->item(QStringLiteral("c"), /*includeDeleted=*/true);
        QVERIFY(tombstone);
        QVERIFY(tombstone->deleted);
        QCOMPARE(tombstone->changeSeq, seq);
        QVERIFY(!_store->childByName(QStringLiteral("root"), QStringLiteral("c.txt")));
        QVERIFY(!idsOf(_store->children(QStringLiteral("root"), QString(), -1)).contains(QStringLiteral("c")));
        QVERIFY(!idsOf(_store->workingSet(QString(), -1)).contains(QStringLiteral("c")));
        QVERIFY(_store->spaceIdFor(QStringLiteral("c")).isEmpty());

        // already deleted, unknown: no change
        QCOMPARE(_store->tombstone(QStringLiteral("c")), 0);
        QCOMPARE(_store->tombstone(QStringLiteral("unknown")), 0);
        QCOMPARE(seqOf(_store->currentAnchor()), seq);

        auto batch = _store->changesSince(anchor, 100);
        QVERIFY(batch.updated.isEmpty());
        QCOMPARE(batch.deletedIds, QStringList{QStringLiteral("c")});

        // an upsert revives it
        const qint64 revived = _store->upsert(makeItem(QStringLiteral("c"), QStringLiteral("root"), QStringLiteral("c.txt")));
        QCOMPARE(revived, seq + 1);
        QVERIFY(_store->item(QStringLiteral("c")));
        batch = _store->changesSince(anchor, 100);
        QCOMPARE(idsOf(batch.updated), QStringList{QStringLiteral("c")});
        QVERIFY(batch.deletedIds.isEmpty());
    }

    void testTombstonedOrRevivedDirectoryIsUnlisted()
    {
        addTree();
        for (const auto &id : {QStringLiteral("docs"), QStringLiteral("sub"), QStringLiteral("root")}) {
            QVERIFY(_store->setChildrenEtag(id, QStringLiteral("listed-") + id));
        }
        QVERIFY(_store->setMaterialized({QStringLiteral("docs"), QStringLiteral("a"), QStringLiteral("c")}));

        // tombstoneSubtree clears children_etag and materialized of every row it tombstones
        QCOMPARE(_store->tombstoneSubtree(QStringLiteral("docs")), 4);
        for (const auto &id : {QStringLiteral("docs"), QStringLiteral("sub"), QStringLiteral("a")}) {
            const auto row = _store->item(id, /*includeDeleted=*/true);
            QVERIFY2(row->childrenEtag.isNull(), qPrintable(id));
            QVERIFY2(!row->materialized, qPrintable(id));
        }
        // tombstone() too
        QVERIFY(_store->tombstone(QStringLiteral("c")) > 0);
        QVERIFY(!_store->item(QStringLiteral("c"), true)->materialized);
        // untouched rows keep theirs
        QCOMPARE(_store->item(QStringLiteral("root"))->childrenEtag, QStringLiteral("listed-root"));

        // a revived directory stays unlisted, also after its children_etag was set behind the tombstone
        QVERIFY(_store->setChildrenEtag(QStringLiteral("sub"), QStringLiteral("stale")));
        QVERIFY(_store->upsert(makeItem(QStringLiteral("docs"), QStringLiteral("root"), QStringLiteral("docs"), true)) > 0);
        QVERIFY(_store->upsert(makeItem(QStringLiteral("sub"), QStringLiteral("docs"), QStringLiteral("sub"), true)) > 0);
        QVERIFY(_store->item(QStringLiteral("docs"))->childrenEtag.isNull());
        QVERIFY(_store->item(QStringLiteral("sub"))->childrenEtag.isNull());
        // a live row's children_etag survives an upsert
        QVERIFY(_store->setChildrenEtag(QStringLiteral("docs"), QStringLiteral("relisted")));
        QVERIFY(_store->upsert(makeItem(QStringLiteral("docs"), QStringLiteral("root"), QStringLiteral("Documents"), true)) > 0);
        QCOMPARE(_store->item(QStringLiteral("docs"))->childrenEtag, QStringLiteral("relisted"));

        // removeSpace tombstones the same way
        QVERIFY(_store->removeSpace(spaceA));
        QVERIFY(_store->item(QStringLiteral("root"), true)->childrenEtag.isNull());
    }

    void testTombstoneSubtree()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();

        QCOMPARE(_store->tombstoneSubtree(QStringLiteral("docs")), 4);
        for (const auto &id : {QStringLiteral("docs"), QStringLiteral("a"), QStringLiteral("sub"), QStringLiteral("b")}) {
            QVERIFY2(!_store->item(id), qPrintable(id));
            QVERIFY(_store->item(id, /*includeDeleted=*/true)->deleted);
        }
        QVERIFY(_store->item(QStringLiteral("root")));
        QVERIFY(_store->item(QStringLiteral("c")));

        // one seq per row: pages of one row each report every id exactly once
        QStringList deleted;
        QByteArray current = anchor;
        int pages = 0;
        while (true) {
            const auto batch = _store->changesSince(current, 1);
            QVERIFY(!batch.expired);
            QVERIFY(batch.updated.isEmpty());
            deleted += batch.deletedIds;
            current = batch.newAnchor;
            ++pages;
            if (!batch.moreComing) {
                break;
            }
        }
        QCOMPARE(pages, 4);
        QCOMPARE(sorted(deleted), sorted({QStringLiteral("docs"), QStringLiteral("a"), QStringLiteral("sub"), QStringLiteral("b")}));

        QCOMPARE(_store->tombstoneSubtree(QStringLiteral("docs")), 0);
        QCOMPARE(_store->tombstoneSubtree(QStringLiteral("unknown")), 0);
        // the domain root is no row: nothing is wiped
        QCOMPARE(_store->tombstoneSubtree(rootContainerId()), 0);
        QVERIFY(_store->item(QStringLiteral("c")));
    }

    void testTombstoneSubtreeBelowATombstone()
    {
        addTree();
        QVERIFY(_store->tombstone(QStringLiteral("docs")) > 0);
        const qint64 seq = _store->currentSeq();
        // the walk continues through the tombstone to the live rows below it; only those take a seq
        QCOMPARE(_store->tombstoneSubtree(QStringLiteral("docs")), 3);
        QVERIFY(!_store->item(QStringLiteral("b")));
        QCOMPARE(_store->currentSeq(), seq + 3);
    }

    // W1-C review finding B
    void testTombstoneSubtreeOfDeletedSubtreeTakesNoSeq()
    {
        addTree();
        QCOMPARE(_store->tombstoneSubtree(QStringLiteral("docs")), 4);
        const QByteArray anchor = _store->currentAnchor();
        QCOMPARE(_store->tombstoneSubtree(QStringLiteral("docs")), 0);
        QCOMPARE(_store->tombstoneSubtree(QStringLiteral("sub")), 0);
        QCOMPARE(_store->currentAnchor(), anchor);
        // the same through removeSpace on already tombstoned items
        QVERIFY(_store->tombstone(QStringLiteral("c")) > 0);
        QVERIFY(_store->tombstone(QStringLiteral("root")) > 0);
        const QByteArray anchor2 = _store->currentAnchor();
        QVERIFY(_store->removeSpace(spaceA));
        QCOMPARE(_store->currentAnchor(), anchor2);
    }

    void testForeignOrMalformedAnchorIsExpired_data()
    {
        QTest::addColumn<QByteArray>("anchor");
        QTest::newRow("foreign uuid") << QByteArrayLiteral("00000000-0000-0000-0000-000000000000|1");
        QTest::newRow("empty") << QByteArray();
        QTest::newRow("no separator") << QByteArrayLiteral("garbage");
        QTest::newRow("no uuid") << QByteArrayLiteral("|1");
        QTest::newRow("not a number") << QByteArrayLiteral("<uuid>|x");
        QTest::newRow("negative") << QByteArrayLiteral("<uuid>|-1");
        QTest::newRow("from the future") << QByteArrayLiteral("<uuid>|100");
    }

    void testForeignOrMalformedAnchorIsExpired()
    {
        QFETCH(QByteArray, anchor);
        addTree();
        anchor.replace("<uuid>", _store->storeUuid().toUtf8());
        const auto batch = _store->changesSince(anchor, 10);
        QVERIFY(batch.expired);
        QVERIFY(batch.updated.isEmpty());
        QVERIFY(batch.deletedIds.isEmpty());

        QVERIFY(!_store->changesSince(_store->storeUuid().toUtf8() + "|0", 10).expired);
        QVERIFY(!_store->changesSince(_store->currentAnchor(), 10).expired);
    }

    void testPrunedAnchorIsExpired()
    {
        addTree();
        const QByteArray beforeA = _store->currentAnchor();
        const qint64 seqA = _store->tombstone(QStringLiteral("a"));
        const QByteArray atA = _store->currentAnchor();
        const qint64 seqB = _store->tombstone(QStringLiteral("b"));
        QVERIFY(_store->upsert(makeItem(QStringLiteral("d"), QStringLiteral("root"), QStringLiteral("d.txt"))) > 0);

        // only tombstones below seqB go
        QCOMPARE(_store->pruneTombstones(seqB), 1);
        QVERIFY(!_store->item(QStringLiteral("a"), /*includeDeleted=*/true));
        QVERIFY(_store->item(QStringLiteral("b"), /*includeDeleted=*/true));
        // live rows are never pruned, whatever their seq
        QVERIFY(_store->item(QStringLiteral("root")));

        // an anchor from before the pruned deletion missed it
        QVERIFY(_store->changesSince(beforeA, 100).expired);
        QVERIFY(_store->changesSince(_store->storeUuid().toUtf8() + "|0", 100).expired);
        // an anchor that saw it did not
        const auto batch = _store->changesSince(atA, 100);
        QVERIFY(!batch.expired);
        QCOMPARE(batch.deletedIds, QStringList{QStringLiteral("b")});
        QCOMPARE(idsOf(batch.updated), QStringList{QStringLiteral("d")});
        QCOMPARE(seqOf(atA), seqA);

        // nothing to prune: the horizon stays
        QCOMPARE(_store->pruneTombstones(seqA), 0);
        QVERIFY(!_store->changesSince(atA, 100).expired);

        // the horizon survives a reopen
        _store->close();
        QVERIFY(_store->open(dbPath()));
        QVERIFY(_store->changesSince(beforeA, 100).expired);
        QVERIFY(!_store->changesSince(atA, 100).expired);
    }

    void testPruneBetweenTwoPagesExpiresTheNextPage()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();
        QVERIFY(_store->tombstone(QStringLiteral("c")) > 0);
        QVERIFY(_store->tombstone(QStringLiteral("a")) > 0);
        QVERIFY(_store->tombstone(QStringLiteral("b")) > 0);

        const auto first = _store->changesSince(anchor, 1);
        QVERIFY(!first.expired);
        QCOMPARE(first.deletedIds, QStringList{QStringLiteral("c")});
        QVERIFY(first.moreComing);

        // the tombstones of a and b go before the next page is asked for
        QCOMPARE(_store->pruneTombstones(_store->currentSeq() + 1), 3);
        const auto second = _store->changesSince(first.newAnchor, 1);
        QVERIFY(second.expired);
        QVERIFY(second.deletedIds.isEmpty());
    }

    void testRelativePath()
    {
        addTree();
        QVERIFY(_store->upsert(makeItem(QStringLiteral("u"), QStringLiteral("sub"), QStringLiteral("пятницы ü.txt"))) > 0);

        QCOMPARE(_store->relativePath(QStringLiteral("root")), QString());
        QVERIFY(_store->relativePath(QStringLiteral("root"))->isEmpty());
        QCOMPARE(_store->relativePath(QStringLiteral("c")), QStringLiteral("c.txt"));
        QCOMPARE(_store->relativePath(QStringLiteral("docs")), QStringLiteral("docs"));
        QCOMPARE(_store->relativePath(QStringLiteral("b")), QStringLiteral("docs/sub/b.txt"));
        QCOMPARE(_store->relativePath(QStringLiteral("u")), QStringLiteral("docs/sub/пятницы ü.txt"));
        QCOMPARE(_store->relativePath(QStringLiteral("unknown")), std::nullopt);

        // a deleted item or one below a deleted directory has no path
        QVERIFY(_store->tombstone(QStringLiteral("sub")) > 0);
        QCOMPARE(_store->relativePath(QStringLiteral("sub")), std::nullopt);
        QCOMPARE(_store->relativePath(QStringLiteral("b")), std::nullopt);

        // a parent cycle ends the walk
        QVERIFY(_store->upsert(makeItem(QStringLiteral("p"), QStringLiteral("q"), QStringLiteral("p"), true)) > 0);
        QVERIFY(_store->upsert(makeItem(QStringLiteral("q"), QStringLiteral("p"), QStringLiteral("q"), true)) > 0);
        QCOMPARE(_store->relativePath(QStringLiteral("p")), std::nullopt);
    }

    void testSpaceIdFor()
    {
        addTree();
        QVERIFY(_store->upsert(makeItem(QStringLiteral("rootB"), rootContainerId(), QStringLiteral("Project"), true, spaceB)) > 0);
        QCOMPARE(_store->spaceIdFor(QStringLiteral("b")), spaceA);
        QCOMPARE(_store->spaceIdFor(QStringLiteral("rootB")), spaceB);
        QVERIFY(_store->spaceIdFor(QStringLiteral("unknown")).isEmpty());
        QVERIFY(_store->spaceIdFor(rootContainerId()).isEmpty());
    }

    void testFreshAfterFileDeletion()
    {
        addTree();
        const QString oldUuid = _store->storeUuid();
        const QByteArray oldAnchor = _store->currentAnchor();
        _store->close();
        // a clean close leaves no WAL behind
        QVERIFY(!QFileInfo::exists(dbPath() + QStringLiteral("-wal")));
        QVERIFY(QFile::remove(dbPath()));

        QVERIFY(_store->open(dbPath()));
        QVERIFY(_store->isFresh());
        QVERIFY(_store->storeUuid() != oldUuid);
        QCOMPARE(_store->currentAnchor(), _store->storeUuid().toUtf8() + "|0");
        QVERIFY(!_store->item(QStringLiteral("a")));
        QVERIFY(_store->workingSet(QString(), -1).isEmpty());
        QVERIFY(_store->changesSince(oldAnchor, 10).expired);
    }

    void testFreshAfterFailedIntegrityCheck()
    {
        addTree();
        const QString oldUuid = _store->storeUuid();
        const qint64 rootPage = rawQuery(dbPath(), "SELECT rootpage FROM sqlite_master WHERE name = 'items_change_seq'").toLongLong();
        const qint64 pageSize = rawQuery(dbPath(), "PRAGMA page_size").toLongLong();
        QVERIFY(rootPage > 1);
        QVERIFY(pageSize > 0);
        _store->close();
        QVERIFY(!QFileInfo::exists(dbPath() + QStringLiteral("-wal")));

        // break the index's b-tree page type: quick_check fails, SqlDatabase deletes the file
        QFile file(dbPath());
        QVERIFY(file.open(QIODevice::ReadWrite));
        QVERIFY(file.seek((rootPage - 1) * pageSize));
        QCOMPARE(file.write(QByteArray(1, '\x00')), 1);
        file.close();

        QVERIFY(_store->open(dbPath()));
        QVERIFY(_store->isFresh());
        QVERIFY(_store->storeUuid() != oldUuid);
        QVERIFY(!_store->item(QStringLiteral("a")));
    }

    void testDestroyedTransactionRollsBack()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();
        {
            ItemStore::Transaction transaction(*_store);
            QCOMPARE(_store->upsert(makeItem(QStringLiteral("new"), QStringLiteral("root"), QStringLiteral("new.txt"))), seqOf(anchor) + 1);
            QVERIFY(_store->tombstone(QStringLiteral("c")) > 0);
            QVERIFY(_store->setPin(QStringLiteral("a"), PinState::AlwaysLocal) > 0);
            QVERIFY(_store->setMaterialized({QStringLiteral("a")}));
            // visible inside the transaction
            QVERIFY(_store->item(QStringLiteral("new")));
        }
        QVERIFY(!_store->item(QStringLiteral("new")));
        QVERIFY(_store->item(QStringLiteral("c")));
        QCOMPARE(_store->item(QStringLiteral("a"))->pin, PinState::Inherited);
        QCOMPARE(_store->item(QStringLiteral("a"))->metaRev, 0);
        QVERIFY(!_store->item(QStringLiteral("a"))->materialized);
        // the sequence counter rolled back too
        QCOMPARE(_store->currentAnchor(), anchor);
        QCOMPARE(_store->currentSeq(), seqOf(anchor));
        QVERIFY(_store->changesSince(anchor, 10).updated.isEmpty());

        // writes outside a transaction work again afterwards
        QCOMPARE(_store->upsert(makeItem(QStringLiteral("new"), QStringLiteral("root"), QStringLiteral("new.txt"))), seqOf(anchor) + 1);

        // a committed one persists, also across a reopen
        {
            ItemStore::Transaction transaction(*_store);
            QVERIFY(_store->upsert(makeItem(QStringLiteral("new2"), QStringLiteral("root"), QStringLiteral("new2.txt"))) > 0);
            QVERIFY(_store->tombstone(QStringLiteral("c")) > 0);
            QVERIFY(transaction.commit());
            // committing twice is an error, not a crash
            QVERIFY(!transaction.commit());
        }
        _store->close();
        QVERIFY(_store->open(dbPath()));
        QVERIFY(_store->item(QStringLiteral("new2")));
        QVERIFY(!_store->item(QStringLiteral("c")));
    }

    // W1-C review finding A
    void testFailedWriteInTransactionPersistsNothing()
    {
        addTree();
        const qint64 seqBefore = _store->currentSeq();
        {
            ItemStore::Transaction transaction(*_store);
            QVERIFY(_store->upsert(makeItem(QStringLiteral("first"), QStringLiteral("root"), QStringLiteral("first.txt"))) > 0);

            // the file may not grow: some insert fails with SQLITE_FULL
            const qint64 pages = pragma("PRAGMA page_count");
            QVERIFY(pages > 0);
            QCOMPARE(pragma("PRAGMA max_page_count = " + QByteArray::number(pages)), pages);
            const QString longName(2000, QLatin1Char('x'));
            bool failed = false;
            for (int i = 0; i < 100 && !failed; ++i) {
                failed = _store->upsert(makeItem(QStringLiteral("big%1").arg(i), QStringLiteral("root"), longName + QString::number(i))) < 0;
            }
            QVERIFY(failed);

            // every further write is refused, even one that would fit
            QCOMPARE(pragma("PRAGMA max_page_count = 1000000"), 1000000);
            QCOMPARE(_store->upsert(makeItem(QStringLiteral("after"), QStringLiteral("root"), QStringLiteral("after.txt"))), -1);
            QCOMPARE(_store->tombstone(QStringLiteral("c")), -1);
            QCOMPARE(_store->setPin(QStringLiteral("a"), PinState::AlwaysLocal), -1);
            QVERIFY(!_store->setChildrenEtag(QStringLiteral("docs"), QStringLiteral("e")));
            QVERIFY(!_store->setMaterialized({QStringLiteral("a")}));
            QVERIFY(!_store->upsertSpace(SpaceRow{spaceA, QStringLiteral("root"), {}, QStringLiteral("Personal"), {}}));
            QVERIFY(!transaction.commit());
        }

        const auto checkNothingPersisted = [&] {
            QVERIFY(!_store->item(QStringLiteral("first"), /*includeDeleted=*/true));
            QVERIFY(!_store->item(QStringLiteral("big0"), /*includeDeleted=*/true));
            QVERIFY(!_store->item(QStringLiteral("after"), /*includeDeleted=*/true));
            QVERIFY(_store->item(QStringLiteral("c")));
            QCOMPARE(_store->item(QStringLiteral("a"))->pin, PinState::Inherited);
            QVERIFY(_store->item(QStringLiteral("docs"))->childrenEtag.isNull());
            QVERIFY(!_store->space(spaceA));
            QCOMPARE(_store->currentSeq(), seqBefore);
        };
        checkNothingPersisted();
        _store->close();
        QVERIFY(_store->open(dbPath()));
        checkNothingPersisted();

        // the store works again
        QCOMPARE(_store->upsert(makeItem(QStringLiteral("after"), QStringLiteral("root"), QStringLiteral("after.txt"))), seqBefore + 1);
    }

    // W1-C review round 2: a failed read fails the caller's Transaction too
    void testFailedReadInTransactionFailsIt()
    {
        addTree();
        const qint64 seqBefore = _store->currentSeq();
        {
            ItemStore::Transaction transaction(*_store);
            QVERIFY(_store->upsert(makeItem(QStringLiteral("first"), QStringLiteral("root"), QStringLiteral("first.txt"))) > 0);

            // the read fails (no such table) and answers like an unknown id
            QVERIFY(execOnStore("ALTER TABLE items RENAME TO items_hidden"));
            QVERIFY(!_store->item(QStringLiteral("a")));
            QVERIFY(execOnStore("ALTER TABLE items_hidden RENAME TO items"));

            // reads work again, writes are refused, and nothing commits
            QVERIFY(_store->item(QStringLiteral("a")));
            QCOMPARE(_store->upsert(makeItem(QStringLiteral("after"), QStringLiteral("root"), QStringLiteral("after.txt"))), -1);
            QVERIFY(!transaction.commit());
        }
        QVERIFY(!_store->item(QStringLiteral("first"), /*includeDeleted=*/true));
        QVERIFY(!_store->item(QStringLiteral("after"), /*includeDeleted=*/true));
        QVERIFY(_store->item(QStringLiteral("a")));
        QCOMPARE(_store->currentSeq(), seqBefore);

        // outside a Transaction a failed read changes nothing for later writes
        QVERIFY(execOnStore("ALTER TABLE spaces RENAME TO spaces_hidden"));
        QVERIFY(!_store->space(spaceA));
        QVERIFY(execOnStore("ALTER TABLE spaces_hidden RENAME TO spaces"));
        QCOMPARE(_store->upsert(makeItem(QStringLiteral("after"), QStringLiteral("root"), QStringLiteral("after.txt"))), seqBefore + 1);
    }

    void testTransactionsDoNotNest()
    {
        ItemStore::Transaction outer(*_store);
        {
            ItemStore::Transaction inner(*_store);
            QVERIFY(_store->upsert(makeItem(QStringLiteral("a"), QStringLiteral("root"), QStringLiteral("a.txt"))) > 0);
            QVERIFY(!inner.commit());
        }
        // the inner one neither committed nor rolled back the outer one
        QVERIFY(_store->item(QStringLiteral("a")));
        QVERIFY(outer.commit());
        QVERIFY(_store->item(QStringLiteral("a")));
    }

    void testSetMaterializedReplacesTheWholeSet()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();

        QVERIFY(_store->setMaterialized({QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("docs")}));
        QCOMPARE(_store->materializedDescendants(QStringLiteral("docs")), (QStringList{QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("docs")}));
        QCOMPARE(_store->materializedDescendants(QStringLiteral("sub")), QStringList{QStringLiteral("b")});

        // replace-all, store-wide; unknown ids are ignored
        QVERIFY(_store->setMaterialized({QStringLiteral("b"), QStringLiteral("c"), QStringLiteral("unknown")}));
        QVERIFY(!_store->item(QStringLiteral("a"))->materialized);
        QVERIFY(!_store->item(QStringLiteral("docs"))->materialized);
        QVERIFY(_store->item(QStringLiteral("b"))->materialized);
        QVERIFY(_store->item(QStringLiteral("c"))->materialized);
        QCOMPARE(_store->materializedDescendants(QStringLiteral("root")), (QStringList{QStringLiteral("b"), QStringLiteral("c")}));
        QVERIFY(!_store->item(QStringLiteral("unknown"), /*includeDeleted=*/true));

        // tombstoned items are not reported
        QVERIFY(_store->tombstone(QStringLiteral("c")) > 0);
        QCOMPARE(_store->materializedDescendants(QStringLiteral("root")), QStringList{QStringLiteral("b")});
        QVERIFY(_store->materializedDescendants(QStringLiteral("unknown")).isEmpty());

        QVERIFY(_store->setMaterialized({}));
        QVERIFY(_store->materializedDescendants(QStringLiteral("root")).isEmpty());

        // not wire-visible
        QCOMPARE(seqOf(_store->currentAnchor()), seqOf(anchor) + 1);
    }

    void testSetPin()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();

        const qint64 seq = _store->setPin(QStringLiteral("a"), PinState::AlwaysLocal);
        QCOMPARE(seq, seqOf(anchor) + 1);
        auto a = _store->item(QStringLiteral("a"));
        QCOMPARE(a->pin, PinState::AlwaysLocal);
        QCOMPARE(a->metaRev, 1);
        QCOMPARE(a->changeSeq, seq);
        QCOMPARE(idsOf(_store->changesSince(anchor, 10).updated), QStringList{QStringLiteral("a")});

        // the same pin again: no change
        QCOMPARE(_store->setPin(QStringLiteral("a"), PinState::AlwaysLocal), 0);
        QCOMPARE(_store->item(QStringLiteral("a"))->metaRev, 1);

        QCOMPARE(_store->setPin(QStringLiteral("a"), PinState::Inherited), seq + 1);
        QCOMPARE(_store->item(QStringLiteral("a"))->metaRev, 2);

        QCOMPARE(_store->setPin(QStringLiteral("unknown"), PinState::AlwaysLocal), 0);
        QVERIFY(_store->tombstone(QStringLiteral("c")) > 0);
        QCOMPARE(_store->setPin(QStringLiteral("c"), PinState::AlwaysLocal), 0);
    }

    /// W5-A: the live subtree changed after a seq (deliver before delete), and touch() (announcing items again).
    void testSubtreeChangedAfterAndTouch()
    {
        addTree();
        const qint64 seq = _store->currentSeq();
        QCOMPARE(idsOf(_store->subtreeChangedAfter(QStringLiteral("docs"), seq)), QStringList());
        // in id order of the tree: docs, a, sub, b
        QCOMPARE(_store->subtreeChangedAfter(QStringLiteral("docs"), 0).size(), 4);

        const QByteArray anchor = _store->currentAnchor();
        const qint64 metaRev = _store->item(QStringLiteral("b"))->metaRev;
        QCOMPARE(_store->touch({QStringLiteral("b"), QStringLiteral("unknown")}), 1);
        QCOMPARE(_store->item(QStringLiteral("b"))->metaRev, metaRev + 1);
        QCOMPARE(_store->item(QStringLiteral("b"))->changeSeq, seq + 1);
        QCOMPARE(idsOf(_store->changesSince(anchor, 10).updated), QStringList{QStringLiteral("b")});
        QCOMPARE(idsOf(_store->subtreeChangedAfter(QStringLiteral("docs"), seq)), QStringList{QStringLiteral("b")});
        QCOMPARE(idsOf(_store->subtreeChangedAfter(QStringLiteral("sub"), seq)), QStringList{QStringLiteral("b")});
        QCOMPARE(idsOf(_store->subtreeChangedAfter(QStringLiteral("c"), seq)), QStringList());

        // tombstones are skipped, and the walk stops at them
        QVERIFY(_store->tombstone(QStringLiteral("sub")) > 0);
        QCOMPARE(idsOf(_store->subtreeChangedAfter(QStringLiteral("docs"), seq + 1)), QStringList());
        QCOMPARE(_store->touch({QStringLiteral("sub")}), 0);
        QVERIFY(_store->subtreeChangedAfter(QStringLiteral("unknown"), 0).isEmpty());
    }

    void testSetChildrenEtag()
    {
        addTree();
        const QByteArray anchor = _store->currentAnchor();
        QVERIFY(_store->item(QStringLiteral("docs"))->childrenEtag.isNull());

        QVERIFY(_store->setChildrenEtag(QStringLiteral("docs"), QStringLiteral("etag-docs")));
        QCOMPARE(_store->item(QStringLiteral("docs"))->childrenEtag, QStringLiteral("etag-docs"));
        // set to the same value: still a success
        QVERIFY(_store->setChildrenEtag(QStringLiteral("docs"), QStringLiteral("etag-docs")));
        // an empty etag is not "never listed"
        QVERIFY(_store->setChildrenEtag(QStringLiteral("sub"), QStringLiteral("")));
        QVERIFY(!_store->item(QStringLiteral("sub"))->childrenEtag.isNull());
        // a null one is
        QVERIFY(_store->setChildrenEtag(QStringLiteral("docs"), QString()));
        QVERIFY(_store->item(QStringLiteral("docs"))->childrenEtag.isNull());

        QVERIFY(!_store->setChildrenEtag(QStringLiteral("unknown"), QStringLiteral("e")));
        QCOMPARE(_store->currentAnchor(), anchor);
    }

    void testChildrenWorkingSetAndChildByName()
    {
        addTree();
        for (const auto &name : {QStringLiteral("z.txt"), QStringLiteral("m.txt"), QStringLiteral("B.txt")}) {
            QVERIFY(_store->upsert(makeItem(QStringLiteral("id-") + name, QStringLiteral("docs"), name)) > 0);
        }

        // keyset pages, ordered by id (binary)
        QCOMPARE(idsOf(_store->children(QStringLiteral("docs"), QString(), -1)),
            (QStringList{QStringLiteral("a"), QStringLiteral("id-B.txt"), QStringLiteral("id-m.txt"), QStringLiteral("id-z.txt"), QStringLiteral("sub")}));
        QCOMPARE(idsOf(_store->children(QStringLiteral("docs"), QStringLiteral(""), 2)), (QStringList{QStringLiteral("a"), QStringLiteral("id-B.txt")}));
        QCOMPARE(idsOf(_store->children(QStringLiteral("docs"), QStringLiteral("id-B.txt"), 2)),
            (QStringList{QStringLiteral("id-m.txt"), QStringLiteral("id-z.txt")}));
        QCOMPARE(idsOf(_store->children(QStringLiteral("docs"), QStringLiteral("id-z.txt"), 2)), QStringList{QStringLiteral("sub")});
        QVERIFY(_store->children(QStringLiteral("docs"), QStringLiteral("sub"), 10).isEmpty());
        // afterId need not exist
        QCOMPARE(idsOf(_store->children(QStringLiteral("docs"), QStringLiteral("id-C"), 1)), QStringList{QStringLiteral("id-m.txt")});
        QVERIFY(_store->children(QStringLiteral("unknown"), QString(), 10).isEmpty());

        // the Space roots are the children of the domain root
        QCOMPARE(idsOf(_store->children(rootContainerId(), QString(), -1)), QStringList{QStringLiteral("root")});

        // exact, case-sensitive
        QCOMPARE(_store->childByName(QStringLiteral("docs"), QStringLiteral("a.txt"))->id, QStringLiteral("a"));
        QVERIFY(!_store->childByName(QStringLiteral("docs"), QStringLiteral("A.txt")));
        QVERIFY(!_store->childByName(QStringLiteral("root"), QStringLiteral("a.txt")));

        // the working set pages over every live row exactly once
        QVERIFY(_store->tombstone(QStringLiteral("id-m.txt")) > 0);
        QStringList seen;
        QString afterId;
        while (true) {
            const auto page = _store->workingSet(afterId, 3);
            if (page.isEmpty()) {
                break;
            }
            seen += idsOf(page);
            afterId = page.last().id;
        }
        QCOMPARE(seen.size(), 8);
        QCOMPARE(seen, idsOf(_store->workingSet(QString(), -1)));
        QCOMPARE(seen, sorted(seen));
        QVERIFY(!seen.contains(QStringLiteral("id-m.txt")));
        QCOMPARE(idsOf(_store->children(QStringLiteral("docs"), QString(), -1)).size(), 4);
    }

    // W1-C review ruling 1: the reviewer's probe; with offset paging c would be skipped
    void testKeysetPagingSurvivesDeletionBetweenPages_data()
    {
        QTest::addColumn<bool>("workingSet");
        QTest::newRow("workingSet") << true;
        QTest::newRow("children") << false;
    }

    void testKeysetPagingSurvivesDeletionBetweenPages()
    {
        QFETCH(bool, workingSet);
        for (const auto &id : {QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c"), QStringLiteral("d")}) {
            QVERIFY(_store->upsert(makeItem(id, QStringLiteral("p"), id + QStringLiteral(".txt"))) > 0);
        }
        const auto page = [&](const QString &afterId) {
            return idsOf(workingSet ? _store->workingSet(afterId, 2) : _store->children(QStringLiteral("p"), afterId, 2));
        };
        const QByteArray startAnchor = _store->currentAnchor();

        const QStringList first = page(QString());
        QCOMPARE(first, (QStringList{QStringLiteral("a"), QStringLiteral("b")}));
        QVERIFY(_store->tombstone(QStringLiteral("a")) > 0);
        const QStringList second = page(first.last());
        QCOMPARE(second, (QStringList{QStringLiteral("c"), QStringLiteral("d")}));
        QVERIFY(page(second.last()).isEmpty());

        // every item live at the end was reported exactly once; the deletion comes from the change feed
        QStringList reported = first + second;
        reported.removeAll(QStringLiteral("a"));
        QCOMPARE(reported, idsOf(workingSet ? _store->workingSet(QString(), -1) : _store->children(QStringLiteral("p"), QString(), -1)));
        QVERIFY(_store->currentSeq() != seqOf(startAnchor));
        QCOMPARE(_store->changesSince(startAnchor, 10).deletedIds, QStringList{QStringLiteral("a")});
    }

    void testSubtreeAvailability()
    {
        addTree();
        auto check = [this](const QString &id, VfsItemAvailability expected) {
            const auto result = _store->subtreeAvailability(id);
            QVERIFY2(result, qPrintable(id));
            QCOMPARE(*result, expected);
        };

        const auto unknown = _store->subtreeAvailability(QStringLiteral("unknown"));
        QVERIFY(!unknown);
        QCOMPARE(unknown.error(), Vfs::AvailabilityError::NoSuchItem);

        // nothing materialised
        check(QStringLiteral("docs"), VfsItemAvailability::AllDehydrated);
        check(QStringLiteral("a"), VfsItemAvailability::AllDehydrated);

        // a.txt local, b.txt not
        QVERIFY(_store->setMaterialized({QStringLiteral("docs"), QStringLiteral("a"), QStringLiteral("sub")}));
        check(QStringLiteral("docs"), VfsItemAvailability::Mixed);
        check(QStringLiteral("a"), VfsItemAvailability::AllHydrated);
        check(QStringLiteral("sub"), VfsItemAvailability::AllDehydrated);

        // a directory the system never enumerated counts as dehydrated
        QVERIFY(_store->setMaterialized({QStringLiteral("docs"), QStringLiteral("a"), QStringLiteral("b")}));
        check(QStringLiteral("docs"), VfsItemAvailability::Mixed);

        QVERIFY(_store->setMaterialized({QStringLiteral("docs"), QStringLiteral("a"), QStringLiteral("sub"), QStringLiteral("b")}));
        check(QStringLiteral("docs"), VfsItemAvailability::AllHydrated);

        // pinned: AlwaysLocal for the item and what inherits from it
        QVERIFY(_store->setPin(QStringLiteral("docs"), PinState::AlwaysLocal) > 0);
        check(QStringLiteral("docs"), VfsItemAvailability::AlwaysLocal);
        check(QStringLiteral("b"), VfsItemAvailability::AlwaysLocal);
        check(QStringLiteral("root"), VfsItemAvailability::Mixed);

        // a descendant with another explicit pin makes the subtree's pin mixed
        QVERIFY(_store->setPin(QStringLiteral("b"), PinState::Unspecified) > 0);
        check(QStringLiteral("docs"), VfsItemAvailability::AllHydrated);
        check(QStringLiteral("a"), VfsItemAvailability::AlwaysLocal);
        check(QStringLiteral("b"), VfsItemAvailability::AllHydrated);
        // the same explicit pin as the base doesn't
        QVERIFY(_store->setPin(QStringLiteral("b"), PinState::AlwaysLocal) > 0);
        check(QStringLiteral("docs"), VfsItemAvailability::AlwaysLocal);

        // OnlineOnly over a dehydrated subtree
        QVERIFY(_store->setPin(QStringLiteral("c"), PinState::OnlineOnly) > 0);
        check(QStringLiteral("c"), VfsItemAvailability::OnlineOnly);

        // an empty directory: materialised or not
        QVERIFY(_store->upsert(makeItem(QStringLiteral("empty"), QStringLiteral("root"), QStringLiteral("empty"), true)) > 0);
        check(QStringLiteral("empty"), VfsItemAvailability::AllDehydrated);
        QVERIFY(_store->setMaterialized({QStringLiteral("empty")}));
        check(QStringLiteral("empty"), VfsItemAvailability::AllHydrated);

        // tombstoned rows don't count, and a tombstoned item is unknown
        QVERIFY(_store->setMaterialized({QStringLiteral("docs"), QStringLiteral("a"), QStringLiteral("sub")}));
        QVERIFY(_store->setPin(QStringLiteral("docs"), PinState::Inherited) > 0);
        QVERIFY(_store->setPin(QStringLiteral("b"), PinState::Inherited) > 0);
        check(QStringLiteral("docs"), VfsItemAvailability::Mixed);
        QVERIFY(_store->tombstone(QStringLiteral("b")) > 0);
        check(QStringLiteral("docs"), VfsItemAvailability::AllHydrated);
        QCOMPARE(_store->subtreeAvailability(QStringLiteral("b")).error(), Vfs::AvailabilityError::NoSuchItem);
    }

    void testSpaces()
    {
        addTree();
        QVERIFY(_store->upsert(makeItem(QStringLiteral("rootB"), rootContainerId(), QStringLiteral("Project"), true, spaceB)) > 0);
        QVERIFY(_store->upsert(makeItem(QStringLiteral("x"), QStringLiteral("rootB"), QStringLiteral("x.txt"), false, spaceB)) > 0);

        const SpaceRow a{
            spaceA, QStringLiteral("root"), QUrl(QStringLiteral("https://cloud.example/dav/spaces/a%20b$c")), QStringLiteral("Personal"), QString()};
        const SpaceRow b{
            spaceB, QStringLiteral("rootB"), QUrl(QStringLiteral("https://cloud.example/dav/spaces/b")), QStringLiteral("Project"), QStringLiteral("e1")};
        QVERIFY(_store->upsertSpace(b));
        QVERIFY(_store->upsertSpace(a));

        auto stored = _store->space(spaceA);
        QVERIFY(stored);
        QCOMPARE(stored->rootItemId, QStringLiteral("root"));
        QCOMPARE(stored->davUrl, a.davUrl);
        QCOMPARE(stored->folderName, QStringLiteral("Personal"));
        QVERIFY(stored->lastRootEtag.isEmpty());
        QVERIFY(!_store->space(QStringLiteral("unknown")));

        const auto all = _store->spaces();
        QCOMPARE(all.size(), 2);
        QCOMPARE(all.at(0).spaceId, spaceA);
        QCOMPARE(all.at(1).spaceId, spaceB);
        QCOMPARE(all.at(1).lastRootEtag, QStringLiteral("e1"));

        // upsert replaces
        auto updated = a;
        updated.lastRootEtag = QStringLiteral("e2");
        updated.folderName = QStringLiteral("Personal (2)");
        QVERIFY(_store->upsertSpace(updated));
        QCOMPARE(_store->space(spaceA)->lastRootEtag, QStringLiteral("e2"));
        QCOMPARE(_store->space(spaceA)->folderName, QStringLiteral("Personal (2)"));
        QCOMPARE(_store->spaces().size(), 2);

        // removing a Space tombstones its items, one seq each
        const QByteArray anchor = _store->currentAnchor();
        QVERIFY(_store->removeSpace(spaceB));
        QVERIFY(!_store->space(spaceB));
        QCOMPARE(_store->spaces().size(), 1);
        QVERIFY(!_store->item(QStringLiteral("rootB")));
        QVERIFY(!_store->item(QStringLiteral("x")));
        QVERIFY(_store->item(QStringLiteral("a")));
        const auto batch = _store->changesSince(anchor, 1);
        QCOMPARE(batch.deletedIds.size(), 1);
        QVERIFY(batch.moreComing);
        QCOMPARE(seqOf(_store->currentAnchor()), seqOf(anchor) + 2);

        QVERIFY(_store->removeSpace(QStringLiteral("unknown")));
    }

    void testUploads()
    {
        addTree();
        const qint64 seq = _store->currentSeq();
        QVERIFY(!_store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin")));

        auto row = makeUpload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin"));
        row.uploadUrl = QUrl(QStringLiteral("https://cloud.example/data/a%20b?x=1"));
        row.resumes = 2;
        row.restarted = true;
        QVERIFY(_store->saveUpload(row));
        auto stored = _store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin"));
        QVERIFY(stored);
        QCOMPARE(stored->spaceId, spaceA);
        QCOMPARE(stored->parentId, QStringLiteral("docs"));
        QCOMPARE(stored->name, QStringLiteral("big.bin"));
        QCOMPARE(stored->size, row.size);
        QCOMPARE(stored->mtime, row.mtime);
        QCOMPARE(stored->checksum, row.checksum);
        QCOMPARE(stored->uploadUrl, row.uploadUrl);
        QCOMPARE(stored->offset, row.offset);
        QCOMPARE(stored->created, row.created);
        QCOMPARE(stored->expires, row.expires);
        QCOMPARE(stored->resumes, 2);
        QVERIFY(stored->restarted);
        // not wire-visible
        QCOMPARE(_store->currentSeq(), seq);

        // one row per target: saving replaces
        row.offset = 4096;
        row.checksum.clear();
        row.resumes = 0;
        row.restarted = false;
        QVERIFY(_store->saveUpload(row));
        stored = _store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin"));
        QCOMPARE(stored->offset, 4096);
        QVERIFY(stored->checksum.isEmpty());
        QCOMPARE(stored->resumes, 0);
        QVERIFY(!stored->restarted);
        QCOMPARE(rawQuery(dbPath(), "SELECT COUNT(*) FROM uploads"), QStringLiteral("1"));

        // the key is Space, parent and name
        QVERIFY(!_store->upload(spaceB, QStringLiteral("docs"), QStringLiteral("big.bin")));
        QVERIFY(!_store->upload(spaceA, QStringLiteral("root"), QStringLiteral("big.bin")));
        QVERIFY(!_store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("BIG.bin")));
        QVERIFY(_store->saveUpload(makeUpload(spaceB, QStringLiteral("docs"), QStringLiteral("big.bin"))));
        QVERIFY(_store->saveUpload(makeUpload(spaceA, QStringLiteral("root"), QStringLiteral("big.bin"))));
        QCOMPARE(rawQuery(dbPath(), "SELECT COUNT(*) FROM uploads"), QStringLiteral("3"));

        QVERIFY(_store->removeUpload(spaceA, QStringLiteral("root"), QStringLiteral("big.bin")));
        QVERIFY(!_store->upload(spaceA, QStringLiteral("root"), QStringLiteral("big.bin")));
        QVERIFY(_store->removeUpload(spaceA, QStringLiteral("root"), QStringLiteral("big.bin")));
        QVERIFY(_store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin")));
        QCOMPARE(_store->currentSeq(), seq);

        // pruning the expired ones, every Space's
        auto old = makeUpload(spaceB, QStringLiteral("docs"), QStringLiteral("old.bin"));
        old.expires = 1000;
        QVERIFY(_store->saveUpload(old));
        QCOMPARE(_store->pruneUploads(999), 0);
        QCOMPARE(_store->pruneUploads(1000), 1);
        QVERIFY(!_store->upload(spaceB, QStringLiteral("docs"), QStringLiteral("old.bin")));
        QVERIFY(_store->upload(spaceB, QStringLiteral("docs"), QStringLiteral("big.bin")));

        // removing a Space removes its uploads
        QVERIFY(_store->removeSpace(spaceB));
        QVERIFY(!_store->upload(spaceB, QStringLiteral("docs"), QStringLiteral("big.bin")));
        QVERIFY(_store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin")));

        // in a Transaction: rolled back with it
        {
            ItemStore::Transaction transaction(*_store);
            QVERIFY(_store->removeUpload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin")));
        }
        QVERIFY(_store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin")));

        // persisted
        _store->close();
        QVERIFY(!_store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin")));
        QVERIFY(!_store->saveUpload(row));
        QVERIFY(!_store->removeUpload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin")));
        QCOMPARE(_store->pruneUploads(1), -1);
        QVERIFY(_store->open(dbPath()));
        QCOMPARE(_store->upload(spaceA, QStringLiteral("docs"), QStringLiteral("big.bin"))->offset, 4096);
    }

    // The change feed from a held anchor, read in small pages between random writes, must
    // deliver everything: replaying it onto the client's snapshot gives the live working set.
    void testChangeFeedReplayEqualsWorkingSet_data()
    {
        QTest::addColumn<int>("seed");
        for (int seed = 1; seed <= 12; ++seed) {
            QTest::newRow(qPrintable(QStringLiteral("seed %1").arg(seed))) << seed;
        }
    }

    void testChangeFeedReplayEqualsWorkingSet()
    {
        QFETCH(int, seed);
        RandomTree tree(*_store, static_cast<quint64>(seed));
        FeedClient client;
        client.anchor = _store->storeUuid().toUtf8() + "|0";
        QString why;

        const auto compareToStore = [&] {
            QVERIFY2(client.pull(*_store, 1 + tree.rng().below(4), 1000, &why), qPrintable(why));
            QCOMPARE(client.anchor, _store->currentAnchor());
            const auto live = _store->workingSet(QString(), -1);
            QCOMPARE(client.snapshot, projectAll(live));
            QCOMPARE(sorted(idsOf(live)), sorted(tree.liveIds()));
            // relativePath follows every ancestor move and tombstone
            for (const auto &id : tree.pool() + QStringList{QStringLiteral("root")}) {
                QCOMPARE(_store->relativePath(id), tree.expectedPath(id));
            }
        };

        for (int i = 0; i < 400; ++i) {
            tree.step();
            if (QTest::currentTestFailed()) {
                return;
            }
            const int r = tree.rng().below(8);
            if (r < 3) {
                // one small page only: the client lags behind the writes
                QVERIFY2(client.pull(*_store, 1 + tree.rng().below(3), 1, &why), qPrintable(why));
            } else if (r == 3 && i % 50 == 49) {
                compareToStore();
                if (QTest::currentTestFailed()) {
                    return;
                }
            }
        }
        compareToStore();
    }

    // The File Provider protocol: enumerate by keyset pages, then ask for the changes since
    // the anchor taken before the first page. Writes between the pages must not lose or
    // duplicate anything: the enumeration plus the feed is the live set.
    void testKeysetEnumerationInterleavedWithWrites_data()
    {
        QTest::addColumn<int>("seed");
        QTest::addColumn<bool>("workingSet");
        for (int seed = 1; seed <= 12; ++seed) {
            QTest::newRow(qPrintable(QStringLiteral("workingSet seed %1").arg(seed))) << seed << true;
            QTest::newRow(qPrintable(QStringLiteral("children seed %1").arg(seed))) << seed << false;
        }
    }

    void testKeysetEnumerationInterleavedWithWrites()
    {
        QFETCH(int, seed);
        QFETCH(bool, workingSet);
        RandomTree tree(*_store, static_cast<quint64>(seed));
        const QString parent = QStringLiteral("d0");
        for (int i = 0; i < 80; ++i) {
            tree.step();
            QVERIFY(!QTest::currentTestFailed());
        }
        const auto read = [&](const QString &afterId, int limit) {
            return workingSet ? _store->workingSet(afterId, limit) : _store->children(parent, afterId, limit);
        };

        const QByteArray startAnchor = _store->currentAnchor();
        // what is live, according to the model and not to the store's own reads
        const auto modelLive = [&] { return workingSet ? tree.liveIds() : tree.liveChildren(parent); };
        const QStringList liveAtStart = modelLive();
        QCOMPARE(idsOf(read(QString(), -1)), liveAtStart);

        QList<StoredItem> enumerated;
        QString afterId;
        while (true) {
            const auto page = read(afterId, 1 + tree.rng().below(3));
            if (page.isEmpty()) {
                break;
            }
            enumerated += page;
            afterId = page.last().id;
            for (int w = tree.rng().below(4); w > 0; --w) {
                tree.step();
                QVERIFY(!QTest::currentTestFailed());
            }
        }
        const QStringList liveAtEnd = modelLive();
        QCOMPARE(idsOf(read(QString(), -1)), liveAtEnd);

        // keyset order: strictly ascending, so nothing is listed twice
        const QStringList enumeratedIds = idsOf(enumerated);
        for (int i = 1; i < enumeratedIds.size(); ++i) {
            QVERIFY2(enumeratedIds.at(i - 1) < enumeratedIds.at(i), qPrintable(enumeratedIds.join(QLatin1Char(','))));
        }

        // the feed since the start anchor, as the extension reads it
        QMap<QString, QString> held = projectAll(enumerated);
        QSet<QString> touched;
        QByteArray anchor = startAnchor;
        for (int pages = 0;; ++pages) {
            QVERIFY2(pages < 1000, "the feed does not terminate");
            const auto batch = _store->changesSince(anchor, 3);
            QVERIFY(!batch.expired);
            for (const auto &item : batch.updated) {
                touched.insert(item.id);
                if (workingSet || item.parentId == parent) {
                    held.insert(item.id, project(item));
                } else {
                    // moved out of the enumerated container
                    held.remove(item.id);
                }
            }
            for (const auto &id : batch.deletedIds) {
                touched.insert(id);
                held.remove(id);
            }
            anchor = batch.newAnchor;
            if (!batch.moreComing) {
                break;
            }
        }
        QCOMPARE(sorted(held.keys()), sorted(liveAtEnd));
        if (workingSet) {
            QCOMPARE(held, projectAll(_store->workingSet(QString(), -1)));
        }

        // every item live at both ends and not reported by the feed was enumerated exactly once
        for (const auto &id : liveAtStart) {
            if (liveAtEnd.contains(id) && !touched.contains(id)) {
                QCOMPARE(enumeratedIds.count(id), 1);
            }
        }
    }

    // ruling 1 (W0): the Space root keeps name == folderName and parent == rootContainerId()
    // when the upsert is built from the existing row and only etag, perms and children_etag change
    void testSpaceRootRowKeepsItsNameWhenBuiltFromTheExistingRow()
    {
        QVERIFY(_store->upsertSpace(SpaceRow{spaceA, QStringLiteral("root"), {}, QStringLiteral("Personal (2)"), {}}));
        QVERIFY(_store->upsert(makeItem(QStringLiteral("root"), rootContainerId(), QStringLiteral("Personal (2)"), true)) > 0);
        QVERIFY(_store->upsert(makeItem(QStringLiteral("c"), QStringLiteral("root"), QStringLiteral("c.txt"))) > 0);
        const QByteArray anchor = _store->currentAnchor();

        // etag only: stored, not wire-visible
        auto root = _store->item(QStringLiteral("root"));
        root->etag = QStringLiteral("new-etag");
        QCOMPARE(_store->upsert(*root), 0);
        QVERIFY(_store->setChildrenEtag(QStringLiteral("root"), QStringLiteral("listed")));
        QCOMPARE(_store->item(QStringLiteral("root"))->etag, QStringLiteral("new-etag"));
        QCOMPARE(_store->currentAnchor(), anchor);

        // perms: one update of the root, name and parent untouched
        root = _store->item(QStringLiteral("root"));
        root->perms = QStringLiteral("DNVCKR");
        const qint64 seq = _store->upsert(*root);
        QCOMPARE(seq, seqOf(anchor) + 1);
        root = _store->item(QStringLiteral("root"));
        QCOMPARE(root->name, _store->space(spaceA)->folderName);
        QCOMPARE(root->parentId, rootContainerId());
        QCOMPARE(root->childrenEtag, QStringLiteral("listed"));
        QCOMPARE(root->perms, QStringLiteral("DNVCKR"));
        const auto batch = _store->changesSince(anchor, 10);
        QCOMPARE(idsOf(batch.updated), QStringList{QStringLiteral("root")});
        QCOMPARE(batch.updated.first().name, QStringLiteral("Personal (2)"));

        // the root is not part of any path, whatever it is called
        QCOMPARE(_store->relativePath(QStringLiteral("root")), QString());
        QCOMPARE(_store->relativePath(QStringLiteral("c")), QStringLiteral("c.txt"));
        QCOMPARE(idsOf(_store->children(rootContainerId(), QString(), -1)), QStringList{QStringLiteral("root")});
    }

    // Moving or renaming a directory is one change to one row; every descendant's path follows.
    void testRelativePathFollowsMovesOfAncestors()
    {
        addTree();
        QVERIFY(_store->upsert(makeItem(QStringLiteral("arch"), QStringLiteral("root"), QStringLiteral("arch"), true)) > 0);
        QCOMPARE(_store->relativePath(QStringLiteral("b")), QStringLiteral("docs/sub/b.txt"));

        // move docs below arch: one update, a and b are not rewritten
        QByteArray anchor = _store->currentAnchor();
        auto docs = _store->item(QStringLiteral("docs"));
        docs->parentId = QStringLiteral("arch");
        QCOMPARE(_store->upsert(*docs), seqOf(anchor) + 1);
        QCOMPARE(idsOf(_store->changesSince(anchor, 10).updated), QStringList{QStringLiteral("docs")});
        QCOMPARE(_store->relativePath(QStringLiteral("docs")), QStringLiteral("arch/docs"));
        QCOMPARE(_store->relativePath(QStringLiteral("a")), QStringLiteral("arch/docs/a.txt"));
        QCOMPARE(_store->relativePath(QStringLiteral("b")), QStringLiteral("arch/docs/sub/b.txt"));
        QCOMPARE(_store->relativePath(QStringLiteral("c")), QStringLiteral("c.txt"));

        // rename the middle directory
        auto sub = _store->item(QStringLiteral("sub"));
        sub->name = QStringLiteral("sub2");
        QVERIFY(_store->upsert(*sub) > 0);
        QCOMPARE(_store->relativePath(QStringLiteral("b")), QStringLiteral("arch/docs/sub2/b.txt"));

        // lift sub out to the Space root, then move docs back
        sub = _store->item(QStringLiteral("sub"));
        sub->parentId = QStringLiteral("root");
        QVERIFY(_store->upsert(*sub) > 0);
        QCOMPARE(_store->relativePath(QStringLiteral("b")), QStringLiteral("sub2/b.txt"));
        docs = _store->item(QStringLiteral("docs"));
        docs->parentId = QStringLiteral("root");
        QVERIFY(_store->upsert(*docs) > 0);
        QCOMPARE(_store->relativePath(QStringLiteral("a")), QStringLiteral("docs/a.txt"));

        // an ancestor's tombstone removes the path, reviving it brings the path back
        QVERIFY(_store->tombstone(QStringLiteral("sub")) > 0);
        QCOMPARE(_store->relativePath(QStringLiteral("b")), std::nullopt);
        QVERIFY(_store->upsert(*_store->item(QStringLiteral("sub"), /*includeDeleted=*/true)) > 0);
        QCOMPARE(_store->relativePath(QStringLiteral("b")), QStringLiteral("sub2/b.txt"));
    }
};

QTEST_GUILESS_MAIN(TestItemStore)
#include "testitemstore.moc"
