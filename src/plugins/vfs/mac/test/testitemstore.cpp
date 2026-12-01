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
        QCOMPARE(rawQuery(dbPath(), "SELECT schema_version FROM meta"), QStringLiteral("1"));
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
};

QTEST_GUILESS_MAIN(TestItemStore)
#include "testitemstore.moc"
