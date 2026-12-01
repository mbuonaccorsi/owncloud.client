// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "itemstore.h"

#include "fptypes.h"

#include <QDir>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QUuid>

using namespace OCC;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcItemStore, "plugins.vfs.mac.itemstore", QtInfoMsg)

namespace {

constexpr qint64 SchemaVersion = 1;

/// The page size changesSince() uses when it gets a non-positive limit.
constexpr int DefaultChangeLimit = 200;

/*
 * meta holds one row. next_seq is the change_seq the next wire-visible change
 * takes; pruned_seq is the highest change_seq pruneTombstones() deleted, so an
 * anchor below it may have missed a deletion and is expired.
 */
const QByteArray createSchemaSql[] = {
    QByteArrayLiteral("CREATE TABLE meta ("
                      "store_uuid TEXT NOT NULL,"
                      "next_seq INTEGER NOT NULL,"
                      "schema_version INTEGER NOT NULL,"
                      "pruned_seq INTEGER NOT NULL DEFAULT 0)"),
    QByteArrayLiteral("CREATE TABLE items ("
                      "id TEXT PRIMARY KEY NOT NULL,"
                      "space_id TEXT,"
                      "parent_id TEXT,"
                      "name TEXT,"
                      "is_dir INTEGER NOT NULL DEFAULT 0,"
                      "size INTEGER NOT NULL DEFAULT 0,"
                      "mtime INTEGER NOT NULL DEFAULT 0,"
                      "etag TEXT,"
                      "checksum TEXT,"
                      "perms TEXT,"
                      "shared INTEGER NOT NULL DEFAULT 0,"
                      "children_etag TEXT,"
                      "materialized INTEGER NOT NULL DEFAULT 0,"
                      "pin INTEGER NOT NULL DEFAULT 0,"
                      "meta_rev INTEGER NOT NULL DEFAULT 0,"
                      "change_seq INTEGER NOT NULL DEFAULT 0,"
                      "deleted INTEGER NOT NULL DEFAULT 0)"),
    QByteArrayLiteral("CREATE INDEX items_parent_name ON items (parent_id, name)"),
    QByteArrayLiteral("CREATE INDEX items_change_seq ON items (change_seq)"),
    QByteArrayLiteral("CREATE INDEX items_space ON items (space_id)"),
    QByteArrayLiteral("CREATE TABLE spaces ("
                      "space_id TEXT PRIMARY KEY NOT NULL,"
                      "root_item_id TEXT,"
                      "dav_url TEXT,"
                      "folder_name TEXT,"
                      "last_root_etag TEXT)"),
};

// The column order readItem() expects.
#define ITEM_COLUMNS                                                                                                         \
    "id, space_id, parent_id, name, is_dir, size, mtime, etag, checksum, perms, shared, children_etag, materialized, pin, " \
    "meta_rev, change_seq, deleted"

// The ids of the subtree rooted at ?1, ?1 included. With deleted = 0 the walk stops at tombstones.
#define SUBTREE_CTE(CONDITION)                                                                       \
    "WITH RECURSIVE subtree(id) AS ("                                                                \
    "SELECT id FROM items WHERE id = ?1" CONDITION " UNION "                                        \
    "SELECT items.id FROM items JOIN subtree ON items.parent_id = subtree.id" CONDITION ") "

/// Prepares sql. Unlike SqlQuery::prepare() without allow_failure, a failure is returned, not fatal.
bool prepare(SqlQuery &query, const QByteArray &sql)
{
    // 0 is SQLITE_OK; sqlite3.h is not on the plugin's include path
    if (query.prepare(sql, /*allow_failure=*/true) != 0) {
        qCWarning(lcItemStore) << "Could not prepare" << sql << query.error();
        return false;
    }
    return true;
}

StoredItem readItem(const SqlQuery &query)
{
    StoredItem item;
    item.id = query.stringValue(0);
    item.spaceId = query.stringValue(1);
    item.parentId = query.stringValue(2);
    item.name = query.stringValue(3);
    item.isDir = query.intValue(4) != 0;
    item.size = static_cast<qint64>(query.int64Value(5));
    item.mtime = static_cast<qint64>(query.int64Value(6));
    item.etag = query.stringValue(7);
    item.checksum = query.baValue(8);
    item.perms = query.stringValue(9);
    item.shared = query.intValue(10) != 0;
    // stays null for a NULL column: never listed
    item.childrenEtag = query.stringValue(11);
    item.materialized = query.intValue(12) != 0;
    item.pin = static_cast<PinState>(query.intValue(13));
    item.metaRev = static_cast<qint64>(query.int64Value(14));
    item.changeSeq = static_cast<qint64>(query.int64Value(15));
    item.deleted = query.intValue(16) != 0;
    return item;
}

SpaceRow readSpace(const SqlQuery &query)
{
    SpaceRow row;
    row.spaceId = query.stringValue(0);
    row.rootItemId = query.stringValue(1);
    row.davUrl = QUrl::fromEncoded(query.stringValue(2).toUtf8());
    row.folderName = query.stringValue(3);
    row.lastRootEtag = query.stringValue(4);
    return row;
}

/// Appends every row of an executed SELECT of ITEM_COLUMNS to out; false on a database error.
bool readItems(SqlQuery &query, QList<StoredItem> *out)
{
    while (true) {
        const auto next = query.next();
        if (!next.ok) {
            return false;
        }
        if (!next.hasData) {
            return true;
        }
        out->append(readItem(query));
    }
}

/// Collects the first column of every row; nullopt on a database error.
std::optional<QStringList> readStrings(SqlQuery &query)
{
    QStringList out;
    while (true) {
        const auto next = query.next();
        if (!next.ok) {
            return {};
        }
        if (!next.hasData) {
            return out;
        }
        out.append(query.stringValue(0));
    }
}

/// A change of any of these takes a new change_seq. A directory's etag alone does not (see itemstore.h).
bool serverColumnsDiffer(const StoredItem &stored, const StoredItem &incoming)
{
    if (stored.spaceId != incoming.spaceId || stored.parentId != incoming.parentId || stored.name != incoming.name || stored.isDir != incoming.isDir
        || stored.size != incoming.size || stored.mtime != incoming.mtime || stored.checksum != incoming.checksum || stored.perms != incoming.perms
        || stored.shared != incoming.shared) {
        return true;
    }
    return !incoming.isDir && stored.etag != incoming.etag;
}

/// Splits "<store_uuid>|<change_seq>"; false when malformed.
bool parseAnchor(const QByteArray &anchor, QString *uuid, qint64 *seq)
{
    const auto separator = anchor.lastIndexOf('|');
    if (separator <= 0) {
        return false;
    }
    bool ok = false;
    *seq = anchor.mid(separator + 1).toLongLong(&ok);
    *uuid = QString::fromUtf8(anchor.left(separator));
    return ok && *seq >= 0;
}

} // namespace

/*
 * Joins the caller's Transaction if one is active (the caller then commits or rolls
 * back); otherwise begins one and rolls it back unless commit() is called.
 */
class ItemStore::ImplicitTransaction
{
public:
    explicit ImplicitTransaction(ItemStore &store)
        : _store(store)
    {
        if (!_store._db.isOpen()) {
            qCWarning(lcItemStore) << "The store is not open";
            return;
        }
        if (_store._inTransaction) {
            _ok = true;
            return;
        }
        _ok = _owned = _store.beginTransaction();
    }

    ~ImplicitTransaction()
    {
        if (_owned) {
            _store.rollbackTransaction();
        }
    }

    Q_DISABLE_COPY_MOVE(ImplicitTransaction)

    bool ok() const { return _ok; }

    [[nodiscard]] bool commit()
    {
        if (!_owned) {
            return _ok;
        }
        _owned = false;
        return _store.commitTransaction();
    }

private:
    ItemStore &_store;
    bool _ok = false;
    bool _owned = false;
};

ItemStore::Transaction::Transaction(ItemStore &store)
    : _store(store)
{
    if (_store._inTransaction) {
        qCWarning(lcItemStore) << "Transactions are not nestable; this one does nothing";
        return;
    }
    _active = _store.beginTransaction();
}

ItemStore::Transaction::~Transaction()
{
    if (_active) {
        _store.rollbackTransaction();
    }
}

bool ItemStore::Transaction::commit()
{
    if (!_active) {
        return false;
    }
    _active = false;
    return _store.commitTransaction();
}

ItemStore::ItemStore() = default;

ItemStore::~ItemStore()
{
    close();
}

Result<void, QString> ItemStore::open(const QString &path)
{
    close();

    const QString dir = QFileInfo(path).absolutePath();
    if (!QDir().mkpath(dir)) {
        return QStringLiteral("Could not create the directory %1").arg(dir);
    }
    if (!_db.openOrCreateReadWrite(path)) {
        const QString error = QStringLiteral("Could not open %1: %2").arg(path, _db.error());
        _db.close();
        return error;
    }
    if (!setPragmas()) {
        const QString error = QStringLiteral("Could not configure %1: %2").arg(path, _db.error());
        close();
        return error;
    }

    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT name FROM sqlite_master WHERE type = 'table' AND name = 'meta'"))) {
        const QString error = QStringLiteral("Could not read %1: %2").arg(path, query.error());
        close();
        return error;
    }
    const auto next = query.next();
    if (!next.ok) {
        const QString error = QStringLiteral("Could not read %1: %2").arg(path, query.error());
        close();
        return error;
    }

    if (!next.hasData) {
        // a new file, or one SqlDatabase deleted after a failed integrity check
        if (!createSchema()) {
            const QString error = QStringLiteral("Could not create the schema in %1: %2").arg(path, _db.error());
            close();
            return error;
        }
        _fresh = true;
        qCInfo(lcItemStore) << "Created" << path << "store uuid" << _storeUuid;
        return {};
    }

    qint64 version = 0;
    if (!loadMeta(&version)) {
        close();
        return QStringLiteral("Could not read the store metadata of %1").arg(path);
    }
    // No migrations yet: schema v1 is the only one.
    if (version != SchemaVersion) {
        close();
        return QStringLiteral("Unsupported schema version %1 in %2").arg(QString::number(version), path);
    }
    qCInfo(lcItemStore) << "Opened" << path << "store uuid" << _storeUuid;
    return {};
}

void ItemStore::close()
{
    _db.close();
    _storeUuid.clear();
    _fresh = false;
    _inTransaction = false;
}

bool ItemStore::isFresh() const
{
    return _fresh;
}

QString ItemStore::storeUuid() const
{
    return _storeUuid;
}

bool ItemStore::beginTransaction()
{
    if (!_db.isOpen() || _inTransaction) {
        return false;
    }
    if (!_db.transaction()) {
        qCWarning(lcItemStore) << "Could not begin a transaction:" << _db.error();
        return false;
    }
    _inTransaction = true;
    return true;
}

bool ItemStore::commitTransaction()
{
    if (!_inTransaction) {
        return false;
    }
    if (!_db.commit()) {
        qCWarning(lcItemStore) << "Could not commit, rolling back:" << _db.error();
        rollbackTransaction();
        return false;
    }
    _inTransaction = false;
    return true;
}

void ItemStore::rollbackTransaction()
{
    if (!_inTransaction) {
        return;
    }
    _inTransaction = false;
    if (!_db.isOpen()) {
        return;
    }
    // SqlDatabase has no rollback
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("ROLLBACK")) || !query.exec()) {
        qCWarning(lcItemStore) << "Could not roll back:" << query.error();
    }
}

bool ItemStore::setPragmas()
{
    SqlQuery journalMode(_db);
    if (!prepare(journalMode, QByteArrayLiteral("PRAGMA journal_mode=WAL"))) {
        return false;
    }
    const auto next = journalMode.next();
    if (!next.ok) {
        return false;
    }
    if (!next.hasData || journalMode.stringValue(0).compare(QLatin1String("wal"), Qt::CaseInsensitive) != 0) {
        qCWarning(lcItemStore) << "Could not switch to WAL, journal mode is" << (next.hasData ? journalMode.stringValue(0) : QString());
    }

    SqlQuery synchronous(_db);
    return prepare(synchronous, QByteArrayLiteral("PRAGMA synchronous=NORMAL")) && synchronous.next().ok;
}

bool ItemStore::createSchema()
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return false;
    }
    for (const auto &sql : createSchemaSql) {
        SqlQuery query(_db);
        if (!prepare(query, sql) || !query.exec()) {
            qCWarning(lcItemStore) << "Could not create the schema:" << query.error();
            return false;
        }
    }
    const QString uuid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    SqlQuery insert(_db);
    if (!prepare(insert, QByteArrayLiteral("INSERT INTO meta (store_uuid, next_seq, schema_version, pruned_seq) VALUES (?1, 1, ?2, 0)"))) {
        return false;
    }
    insert.bindValue(1, uuid);
    insert.bindValue(2, SchemaVersion);
    if (!insert.exec() || !transaction.commit()) {
        return false;
    }
    _storeUuid = uuid;
    return true;
}

bool ItemStore::loadMeta(qint64 *schemaVersion)
{
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT store_uuid, schema_version FROM meta"))) {
        return false;
    }
    const auto next = query.next();
    if (!next.ok || !next.hasData) {
        qCWarning(lcItemStore) << "No store metadata:" << query.error();
        return false;
    }
    const QString uuid = query.stringValue(0);
    if (uuid.isEmpty()) {
        qCWarning(lcItemStore) << "Empty store uuid";
        return false;
    }
    _storeUuid = uuid;
    *schemaVersion = static_cast<qint64>(query.int64Value(1));
    return true;
}

qint64 ItemStore::takeSeq()
{
    SqlQuery select(_db);
    if (!prepare(select, QByteArrayLiteral("SELECT next_seq FROM meta"))) {
        return -1;
    }
    const auto next = select.next();
    if (!next.ok || !next.hasData) {
        return -1;
    }
    const auto seq = static_cast<qint64>(select.int64Value(0));

    SqlQuery update(_db);
    if (!prepare(update, QByteArrayLiteral("UPDATE meta SET next_seq = ?1"))) {
        return -1;
    }
    update.bindValue(1, seq + 1);
    if (!update.exec()) {
        return -1;
    }
    return seq;
}

qint64 ItemStore::lastSeq()
{
    if (!_db.isOpen()) {
        return -1;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT next_seq - 1 FROM meta"))) {
        return -1;
    }
    const auto next = query.next();
    if (!next.ok || !next.hasData) {
        return -1;
    }
    return static_cast<qint64>(query.int64Value(0));
}

bool ItemStore::loadItem(const QString &id, bool includeDeleted, std::optional<StoredItem> *out)
{
    out->reset();
    if (!_db.isOpen()) {
        return false;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT " ITEM_COLUMNS " FROM items WHERE id = ?1"))) {
        return false;
    }
    query.bindValue(1, id);
    const auto next = query.next();
    if (!next.ok) {
        return false;
    }
    if (next.hasData) {
        auto item = readItem(query);
        if (includeDeleted || !item.deleted) {
            *out = std::move(item);
        }
    }
    return true;
}

int ItemStore::tombstoneIds(const QStringList &ids)
{
    int count = 0;
    for (const auto &id : ids) {
        const qint64 seq = takeSeq();
        if (seq < 0) {
            return -1;
        }
        SqlQuery query(_db);
        if (!prepare(query, QByteArrayLiteral("UPDATE items SET deleted = 1, change_seq = ?1 WHERE id = ?2 AND deleted = 0"))) {
            return -1;
        }
        query.bindValue(1, seq);
        query.bindValue(2, id);
        if (!query.exec()) {
            return -1;
        }
        count += query.numRowsAffected();
    }
    return count;
}

std::optional<QStringList> ItemStore::subtreeIds(const QString &id, bool includeDeleted)
{
    if (!_db.isOpen()) {
        return {};
    }
    SqlQuery query(_db);
    const bool prepared = includeDeleted ? prepare(query, QByteArrayLiteral(SUBTREE_CTE("") "SELECT id FROM subtree ORDER BY id"))
                                         : prepare(query, QByteArrayLiteral(SUBTREE_CTE(" AND items.deleted = 0") "SELECT id FROM subtree ORDER BY id"));
    if (!prepared) {
        return {};
    }
    query.bindValue(1, id);
    return readStrings(query);
}

std::optional<StoredItem> ItemStore::item(const QString &id, bool includeDeleted)
{
    std::optional<StoredItem> out;
    loadItem(id, includeDeleted, &out);
    return out;
}

QList<StoredItem> ItemStore::children(const QString &parentId, int offset, int limit)
{
    QList<StoredItem> out;
    if (!_db.isOpen()) {
        return out;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT " ITEM_COLUMNS " FROM items WHERE parent_id = ?1 AND deleted = 0 ORDER BY name, id LIMIT ?2 OFFSET ?3"))) {
        return out;
    }
    query.bindValue(1, parentId);
    query.bindValue(2, limit);
    query.bindValue(3, offset);
    if (!readItems(query, &out)) {
        out.clear();
    }
    return out;
}

std::optional<StoredItem> ItemStore::childByName(const QString &parentId, const QString &name)
{
    if (!_db.isOpen()) {
        return {};
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT " ITEM_COLUMNS " FROM items WHERE parent_id = ?1 AND name = ?2 AND deleted = 0 ORDER BY id LIMIT 1"))) {
        return {};
    }
    query.bindValue(1, parentId);
    query.bindValue(2, name);
    const auto next = query.next();
    if (!next.ok || !next.hasData) {
        return {};
    }
    return readItem(query);
}

QList<StoredItem> ItemStore::workingSet(int offset, int limit)
{
    QList<StoredItem> out;
    if (!_db.isOpen()) {
        return out;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT " ITEM_COLUMNS " FROM items WHERE deleted = 0 ORDER BY id LIMIT ?1 OFFSET ?2"))) {
        return out;
    }
    query.bindValue(1, limit);
    query.bindValue(2, offset);
    if (!readItems(query, &out)) {
        out.clear();
    }
    return out;
}

qint64 ItemStore::upsert(const StoredItem &item)
{
    if (item.id.isEmpty()) {
        qCWarning(lcItemStore) << "Refusing to store an item without id";
        return -1;
    }
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return -1;
    }
    std::optional<StoredItem> existing;
    if (!loadItem(item.id, /*includeDeleted=*/true, &existing)) {
        return -1;
    }

    const bool wireVisible = !existing || existing->deleted || serverColumnsDiffer(*existing, item);
    if (!wireVisible && existing->etag == item.etag) {
        // nothing changed at all
        return 0;
    }

    qint64 seq = 0;
    if (wireVisible) {
        seq = takeSeq();
        if (seq < 0) {
            return -1;
        }
    }

    SqlQuery query(_db);
    if (!existing) {
        // the local columns get their defaults
        if (!prepare(query, QByteArrayLiteral("INSERT INTO items"
                                              " (id, space_id, parent_id, name, is_dir, size, mtime, etag, checksum, perms, shared, change_seq)"
                                              " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)"))) {
            return -1;
        }
    } else if (wireVisible) {
        // the local columns are kept, a tombstone is revived
        if (!prepare(query, QByteArrayLiteral("UPDATE items SET space_id = ?2, parent_id = ?3, name = ?4, is_dir = ?5, size = ?6, mtime = ?7, etag = ?8,"
                                              " checksum = ?9, perms = ?10, shared = ?11, change_seq = ?12, deleted = 0 WHERE id = ?1"))) {
            return -1;
        }
    } else {
        // a directory's etag alone: stored, but no change for the extension
        if (!prepare(query, QByteArrayLiteral("UPDATE items SET etag = ?2 WHERE id = ?1"))) {
            return -1;
        }
    }

    query.bindValue(1, item.id);
    if (wireVisible) {
        query.bindValue(2, item.spaceId);
        query.bindValue(3, item.parentId);
        query.bindValue(4, item.name);
        query.bindValue(5, item.isDir);
        query.bindValue(6, item.size);
        query.bindValue(7, item.mtime);
        query.bindValue(8, item.etag);
        query.bindValue(9, item.checksum);
        query.bindValue(10, item.perms);
        query.bindValue(11, item.shared);
        query.bindValue(12, seq);
    } else {
        query.bindValue(2, item.etag);
    }
    if (!query.exec() || !transaction.commit()) {
        return -1;
    }
    return seq;
}

qint64 ItemStore::tombstone(const QString &id)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return -1;
    }
    std::optional<StoredItem> existing;
    if (!loadItem(id, /*includeDeleted=*/false, &existing)) {
        return -1;
    }
    if (!existing) {
        return 0;
    }
    const qint64 seq = takeSeq();
    if (seq < 0) {
        return -1;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("UPDATE items SET deleted = 1, change_seq = ?1 WHERE id = ?2"))) {
        return -1;
    }
    query.bindValue(1, seq);
    query.bindValue(2, id);
    if (!query.exec() || !transaction.commit()) {
        return -1;
    }
    return seq;
}

int ItemStore::tombstoneSubtree(const QString &id)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return -1;
    }
    // walk through existing tombstones too, so that no live descendant is left behind
    const auto ids = subtreeIds(id, /*includeDeleted=*/true);
    if (!ids) {
        return -1;
    }
    // one change_seq per row: a batch boundary must never split rows sharing a seq
    const int count = tombstoneIds(*ids);
    if (count < 0 || !transaction.commit()) {
        return -1;
    }
    return count;
}

bool ItemStore::setChildrenEtag(const QString &id, const QString &etag)
{
    if (!_db.isOpen()) {
        return false;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("UPDATE items SET children_etag = ?1 WHERE id = ?2"))) {
        return false;
    }
    query.bindValue(1, etag);
    query.bindValue(2, id);
    return query.exec() && query.numRowsAffected() > 0;
}

bool ItemStore::setMaterialized(const QSet<QString> &ids)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return false;
    }
    SqlQuery clear(_db);
    if (!prepare(clear, QByteArrayLiteral("UPDATE items SET materialized = 0 WHERE materialized != 0")) || !clear.exec()) {
        return false;
    }
    SqlQuery set(_db);
    if (!prepare(set, QByteArrayLiteral("UPDATE items SET materialized = 1 WHERE id = ?1"))) {
        return false;
    }
    for (const auto &id : ids) {
        // ids the store doesn't know are ignored
        set.reset_and_clear_bindings();
        set.bindValue(1, id);
        if (!set.exec()) {
            return false;
        }
    }
    return transaction.commit();
}

qint64 ItemStore::setPin(const QString &id, PinState pin)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return -1;
    }
    std::optional<StoredItem> existing;
    if (!loadItem(id, /*includeDeleted=*/false, &existing)) {
        return -1;
    }
    if (!existing || existing->pin == pin) {
        return 0;
    }
    const qint64 seq = takeSeq();
    if (seq < 0) {
        return -1;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("UPDATE items SET pin = ?1, meta_rev = meta_rev + 1, change_seq = ?2 WHERE id = ?3"))) {
        return -1;
    }
    query.bindValue(1, pin);
    query.bindValue(2, seq);
    query.bindValue(3, id);
    if (!query.exec() || !transaction.commit()) {
        return -1;
    }
    return seq;
}

QByteArray ItemStore::currentAnchor()
{
    const qint64 seq = lastSeq();
    if (seq < 0) {
        return {};
    }
    return _storeUuid.toUtf8() + '|' + QByteArray::number(seq);
}

ChangeBatch ItemStore::changesSince(const QByteArray &anchor, int limit)
{
    ChangeBatch batch;
    batch.expired = true;
    if (!_db.isOpen()) {
        return batch;
    }

    QString uuid;
    qint64 fromSeq = 0;
    if (!parseAnchor(anchor, &uuid, &fromSeq) || uuid != _storeUuid) {
        qCInfo(lcItemStore) << "Foreign or malformed anchor" << anchor;
        return batch;
    }

    SqlQuery meta(_db);
    if (!prepare(meta, QByteArrayLiteral("SELECT next_seq - 1, pruned_seq FROM meta"))) {
        return batch;
    }
    const auto metaNext = meta.next();
    if (!metaNext.ok || !metaNext.hasData) {
        return batch;
    }
    const auto currentSeq = static_cast<qint64>(meta.int64Value(0));
    const auto prunedSeq = static_cast<qint64>(meta.int64Value(1));
    if (fromSeq < prunedSeq || fromSeq > currentSeq) {
        // a deletion after fromSeq may have been pruned; or the anchor is from the future
        qCInfo(lcItemStore) << "Expired anchor" << anchor << "pruned up to" << prunedSeq << "current" << currentSeq;
        return batch;
    }

    if (limit <= 0) {
        limit = DefaultChangeLimit;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT " ITEM_COLUMNS " FROM items WHERE change_seq > ?1 ORDER BY change_seq LIMIT ?2"))) {
        return batch;
    }
    query.bindValue(1, fromSeq);
    // one more than asked for tells whether more are coming
    query.bindValue(2, static_cast<qint64>(limit) + 1);
    QList<StoredItem> rows;
    if (!readItems(query, &rows)) {
        return batch;
    }

    batch.expired = false;
    batch.moreComing = rows.size() > limit;
    if (batch.moreComing) {
        rows.resize(limit);
    }
    // Continue after the last row returned; a complete batch ends at the current anchor
    // (the last seq taken may belong to a row that was changed again or pruned since).
    const qint64 newSeq = batch.moreComing ? rows.last().changeSeq : currentSeq;
    batch.newAnchor = _storeUuid.toUtf8() + '|' + QByteArray::number(newSeq);
    for (auto &row : rows) {
        if (row.deleted) {
            batch.deletedIds.append(row.id);
        } else {
            batch.updated.append(std::move(row));
        }
    }
    return batch;
}

std::optional<QString> ItemStore::relativePath(const QString &id)
{
    QStringList parts;
    QSet<QString> seen;
    QString current = id;
    while (true) {
        std::optional<StoredItem> item;
        if (!loadItem(current, /*includeDeleted=*/false, &item) || !item) {
            return {};
        }
        if (item->parentId == rootContainerId()) {
            // the Space root: not part of the path
            break;
        }
        if (seen.contains(current)) {
            qCWarning(lcItemStore) << "Parent cycle at" << current;
            return {};
        }
        seen.insert(current);
        parts.prepend(item->name);
        current = item->parentId;
    }
    return parts.join(QLatin1Char('/'));
}

QString ItemStore::spaceIdFor(const QString &id)
{
    std::optional<StoredItem> item;
    if (!loadItem(id, /*includeDeleted=*/false, &item) || !item) {
        return {};
    }
    return item->spaceId;
}

/*
 * Mirrors Vfs::availabilityInDb(): a file is hydrated when materialized; a
 * directory that is not materialized has never been enumerated by the system and
 * counts as dehydrated, a materialized one counts as neither. A subtree with
 * nothing dehydrated is AllHydrated (AlwaysLocal when pinned), so an empty
 * materialized directory is too. The pin is the effective one: the nearest
 * non-Inherited pin of the item or an ancestor (Unspecified if none), and
 * Inherited ("mixed") when any descendant has a different explicit pin.
 */
Vfs::AvailabilityResult ItemStore::subtreeAvailability(const QString &id)
{
    std::optional<StoredItem> root;
    if (!loadItem(id, /*includeDeleted=*/false, &root)) {
        return Vfs::AvailabilityError::DbError;
    }
    if (!root) {
        return Vfs::AvailabilityError::NoSuchItem;
    }

    PinState pin = PinState::Unspecified;
    {
        std::optional<StoredItem> current = root;
        QSet<QString> seen;
        while (current && !seen.contains(current->id)) {
            if (current->pin != PinState::Inherited) {
                pin = current->pin;
                break;
            }
            if (current->parentId == rootContainerId()) {
                break;
            }
            seen.insert(current->id);
            const QString parentId = current->parentId;
            if (!loadItem(parentId, /*includeDeleted=*/false, &current)) {
                return Vfs::AvailabilityError::DbError;
            }
        }
    }

    SqlQuery pins(_db);
    if (!prepare(pins, QByteArrayLiteral(SUBTREE_CTE(" AND items.deleted = 0") "SELECT DISTINCT items.pin FROM items JOIN subtree ON items.id = subtree.id"
                                                                                " WHERE items.id != ?1 AND items.pin != 0"))) {
        return Vfs::AvailabilityError::DbError;
    }
    pins.bindValue(1, id);
    while (true) {
        const auto next = pins.next();
        if (!next.ok) {
            return Vfs::AvailabilityError::DbError;
        }
        if (!next.hasData) {
            break;
        }
        if (static_cast<PinState>(pins.intValue(0)) != pin) {
            pin = PinState::Inherited;
        }
    }

    SqlQuery hydration(_db);
    // hydrated files, and dehydrated files or directories
    const auto hydrationSql = QByteArrayLiteral(SUBTREE_CTE(" AND items.deleted = 0")
        "SELECT COUNT(CASE WHEN items.is_dir = 0 AND items.materialized != 0 THEN 1 END),"
        " COUNT(CASE WHEN items.materialized = 0 THEN 1 END)"
        " FROM items JOIN subtree ON items.id = subtree.id");
    if (!prepare(hydration, hydrationSql)) {
        return Vfs::AvailabilityError::DbError;
    }
    hydration.bindValue(1, id);
    const auto next = hydration.next();
    if (!next.ok || !next.hasData) {
        return Vfs::AvailabilityError::DbError;
    }
    const bool hasHydrated = hydration.int64Value(0) > 0;
    const bool hasDehydrated = hydration.int64Value(1) > 0;

    if (hasDehydrated) {
        if (hasHydrated) {
            return VfsItemAvailability::Mixed;
        }
        return pin == PinState::OnlineOnly ? VfsItemAvailability::OnlineOnly : VfsItemAvailability::AllDehydrated;
    }
    return pin == PinState::AlwaysLocal ? VfsItemAvailability::AlwaysLocal : VfsItemAvailability::AllHydrated;
}

QStringList ItemStore::materializedDescendants(const QString &id)
{
    if (!_db.isOpen()) {
        return {};
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral(SUBTREE_CTE(" AND items.deleted = 0") "SELECT items.id FROM items JOIN subtree ON items.id = subtree.id"
                                                                                " WHERE items.materialized != 0 ORDER BY items.id"))) {
        return {};
    }
    query.bindValue(1, id);
    return readStrings(query).value_or(QStringList());
}

bool ItemStore::upsertSpace(const SpaceRow &row)
{
    if (!_db.isOpen()) {
        return false;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("INSERT OR REPLACE INTO spaces (space_id, root_item_id, dav_url, folder_name, last_root_etag)"
                                          " VALUES (?1, ?2, ?3, ?4, ?5)"))) {
        return false;
    }
    query.bindValue(1, row.spaceId);
    query.bindValue(2, row.rootItemId);
    query.bindValue(3, QString::fromUtf8(row.davUrl.toEncoded()));
    query.bindValue(4, row.folderName);
    query.bindValue(5, row.lastRootEtag);
    return query.exec();
}

/*
 * Also tombstones the Space's items, one change_seq each, so that they leave
 * the working set; callers may have done that already (tombstoneSubtree of the root).
 */
bool ItemStore::removeSpace(const QString &spaceId)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return false;
    }
    SqlQuery select(_db);
    if (!prepare(select, QByteArrayLiteral("SELECT id FROM items WHERE space_id = ?1 AND deleted = 0 ORDER BY id"))) {
        return false;
    }
    select.bindValue(1, spaceId);
    const auto ids = readStrings(select);
    if (!ids || tombstoneIds(*ids) < 0) {
        return false;
    }
    SqlQuery remove(_db);
    if (!prepare(remove, QByteArrayLiteral("DELETE FROM spaces WHERE space_id = ?1"))) {
        return false;
    }
    remove.bindValue(1, spaceId);
    return remove.exec() && transaction.commit();
}

std::optional<SpaceRow> ItemStore::space(const QString &spaceId)
{
    if (!_db.isOpen()) {
        return {};
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT space_id, root_item_id, dav_url, folder_name, last_root_etag FROM spaces WHERE space_id = ?1"))) {
        return {};
    }
    query.bindValue(1, spaceId);
    const auto next = query.next();
    if (!next.ok || !next.hasData) {
        return {};
    }
    return readSpace(query);
}

QList<SpaceRow> ItemStore::spaces()
{
    QList<SpaceRow> out;
    if (!_db.isOpen()) {
        return out;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT space_id, root_item_id, dav_url, folder_name, last_root_etag FROM spaces ORDER BY space_id"))) {
        return out;
    }
    while (true) {
        const auto next = query.next();
        if (!next.ok) {
            return {};
        }
        if (!next.hasData) {
            return out;
        }
        out.append(readSpace(query));
    }
}

int ItemStore::pruneTombstones(qint64 belowSeq)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return -1;
    }
    SqlQuery select(_db);
    if (!prepare(select, QByteArrayLiteral("SELECT COUNT(*), COALESCE(MAX(change_seq), 0) FROM items WHERE deleted != 0 AND change_seq < ?1"))) {
        return -1;
    }
    select.bindValue(1, belowSeq);
    const auto next = select.next();
    if (!next.ok || !next.hasData) {
        return -1;
    }
    const int count = select.intValue(0);
    const auto maxSeq = static_cast<qint64>(select.int64Value(1));
    if (count == 0) {
        return 0;
    }

    SqlQuery remove(_db);
    if (!prepare(remove, QByteArrayLiteral("DELETE FROM items WHERE deleted != 0 AND change_seq < ?1"))) {
        return -1;
    }
    remove.bindValue(1, belowSeq);
    SqlQuery horizon(_db);
    if (!remove.exec() || !prepare(horizon, QByteArrayLiteral("UPDATE meta SET pruned_seq = MAX(pruned_seq, ?1)"))) {
        return -1;
    }
    horizon.bindValue(1, maxSeq);
    if (!horizon.exec() || !transaction.commit()) {
        return -1;
    }
    return count;
}
