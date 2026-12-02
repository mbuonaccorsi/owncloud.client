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

/// v1: meta, items, spaces. v2: uploads.
constexpr qint64 SchemaVersion = 2;

/// The page size changesSince() uses when it gets a non-positive limit.
constexpr int DefaultChangeLimit = 200;

// v2; upload_offset, as OFFSET is an SQL keyword
const QByteArray createUploadsSql = QByteArrayLiteral("CREATE TABLE uploads ("
                                                      "space_id TEXT NOT NULL,"
                                                      "parent_id TEXT NOT NULL,"
                                                      "name TEXT NOT NULL,"
                                                      "size INTEGER NOT NULL,"
                                                      "mtime INTEGER NOT NULL,"
                                                      "checksum TEXT NOT NULL,"
                                                      "upload_url TEXT NOT NULL,"
                                                      "upload_offset INTEGER NOT NULL DEFAULT 0,"
                                                      "created INTEGER NOT NULL,"
                                                      "expires INTEGER NOT NULL DEFAULT 0,"
                                                      "resumes INTEGER NOT NULL DEFAULT 0,"
                                                      "restarted INTEGER NOT NULL DEFAULT 0,"
                                                      "PRIMARY KEY (space_id, parent_id, name))");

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
    // childByName()
    QByteArrayLiteral("CREATE INDEX items_parent_name ON items (parent_id, name)"),
    // keyset paging of children()
    QByteArrayLiteral("CREATE INDEX items_parent_id ON items (parent_id, id)"),
    QByteArrayLiteral("CREATE INDEX items_change_seq ON items (change_seq)"),
    QByteArrayLiteral("CREATE INDEX items_space ON items (space_id)"),
    QByteArrayLiteral("CREATE TABLE spaces ("
                      "space_id TEXT PRIMARY KEY NOT NULL,"
                      "root_item_id TEXT,"
                      "dav_url TEXT,"
                      "folder_name TEXT,"
                      "last_root_etag TEXT)"),
    createUploadsSql,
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

#define UPLOAD_COLUMNS "space_id, parent_id, name, size, mtime, checksum, upload_url, upload_offset, created, expires, resumes, restarted"

UploadRow readUpload(const SqlQuery &query)
{
    UploadRow row;
    row.spaceId = query.stringValue(0);
    row.parentId = query.stringValue(1);
    row.name = query.stringValue(2);
    row.size = static_cast<qint64>(query.int64Value(3));
    row.mtime = static_cast<qint64>(query.int64Value(4));
    row.checksum = query.baValue(5);
    row.uploadUrl = QUrl::fromEncoded(query.baValue(6));
    row.offset = static_cast<qint64>(query.int64Value(7));
    row.created = static_cast<qint64>(query.int64Value(8));
    row.expires = static_cast<qint64>(query.int64Value(9));
    row.resumes = query.intValue(10);
    row.restarted = query.intValue(11) != 0;
    return row;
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

/// All server columns are equal: there is nothing to write.
bool serverColumnsEqual(const StoredItem &a, const StoredItem &b)
{
    return a.spaceId == b.spaceId && a.parentId == b.parentId && a.name == b.name && a.isDir == b.isDir && a.size == b.size && a.mtime == b.mtime
        && a.etag == b.etag && a.checksum == b.checksum && a.perms == b.perms && a.shared == b.shared;
}

/** The change takes a new change_seq (see itemstore.h).
 *
 * For a directory only its name, parent, perms, shared and type count: its etag,
 * size and mtime change with everything below it and are part of no item version.
 */
bool isWireVisibleChange(const StoredItem &stored, const StoredItem &incoming)
{
    if (stored.isDir != incoming.isDir) {
        return true;
    }
    if (incoming.isDir) {
        return stored.name != incoming.name || stored.parentId != incoming.parentId || stored.perms != incoming.perms || stored.shared != incoming.shared;
    }
    return !serverColumnsEqual(stored, incoming);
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
 * Joins the caller's Transaction if one is active; otherwise begins one and rolls it
 * back unless commit() is called. Every successful write path ends with commit(), so
 * a joined write that ends without it failed: it marks the caller's Transaction
 * failed, and a failed Transaction refuses further writes (SQLite may already have
 * rolled it back, and later writes would then each commit on their own).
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
            if (_store._transactionFailed) {
                qCWarning(lcItemStore) << "Refusing a write: an earlier statement of this transaction failed";
                return;
            }
            _ok = _joined = true;
            return;
        }
        _ok = _owned = _store.beginTransaction();
    }

    ~ImplicitTransaction()
    {
        if (_owned) {
            _store.rollbackTransaction();
        } else if (_joined) {
            _store._transactionFailed = true;
        }
    }

    Q_DISABLE_COPY_MOVE(ImplicitTransaction)

    bool ok() const { return _ok; }

    [[nodiscard]] bool commit()
    {
        if (_owned) {
            _owned = false;
            return _store.commitTransaction();
        }
        if (_joined) {
            // the caller's Transaction commits
            _joined = false;
            return true;
        }
        return false;
    }

private:
    ItemStore &_store;
    bool _ok = false;
    bool _owned = false;
    bool _joined = false;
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
    if (_store._transactionFailed) {
        qCWarning(lcItemStore) << "A statement of this transaction failed, rolling back";
        _store.rollbackTransaction();
        return false;
    }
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
    const auto opened = openDatabase(path);
    if (!opened) {
        return opened;
    }

    bool hasSchema = false;
    {
        SqlQuery query(_db);
        if (!prepare(query, QByteArrayLiteral("SELECT name FROM sqlite_master WHERE type = 'table' AND name = 'meta'"))) {
            const QString error = QStringLiteral("Could not read %1: %2").arg(path, query.error());
            close();
            return error;
        }
        const auto next = step(query);
        if (!next.ok) {
            const QString error = QStringLiteral("Could not read %1: %2").arg(path, query.error());
            close();
            return error;
        }
        hasSchema = next.hasData;
    }

    if (!hasSchema) {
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
    switch (loadMeta(&version)) {
    case MetaState::Ok:
        break;
    case MetaState::Unreadable:
        qCWarning(lcItemStore) << "Unreadable store metadata in" << path << "- recreating the store";
        return recreate(path);
    case MetaState::Error: {
        const QString error = QStringLiteral("Could not read the store metadata of %1: %2").arg(path, _db.error());
        close();
        return error;
    }
    }
    if (version > SchemaVersion) {
        // written by a newer client: the store is a cache of the server, start over
        qCWarning(lcItemStore) << "Schema version" << version << "of" << path << "is newer than" << SchemaVersion << "- recreating the store";
        return recreate(path);
    }
    if (version < SchemaVersion && !migrate(version)) {
        const QString error = QStringLiteral("Could not migrate %1 from schema version %2: %3").arg(path, QString::number(version), _db.error());
        close();
        return error;
    }

    reloadSeq();
    if (_lastSeq < 0) {
        close();
        return QStringLiteral("Could not read the sequence number of %1").arg(path);
    }
    qCInfo(lcItemStore) << "Opened" << path << "store uuid" << _storeUuid;
    return {};
}

Result<void, QString> ItemStore::openDatabase(const QString &path)
{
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
    return {};
}

Result<void, QString> ItemStore::recreate(const QString &path)
{
    close();
    for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
        QFile file(path + suffix);
        if (file.exists() && !file.remove()) {
            return QStringLiteral("Could not delete %1: %2").arg(file.fileName(), file.errorString());
        }
    }
    const auto opened = openDatabase(path);
    if (!opened) {
        return opened;
    }
    if (!createSchema()) {
        const QString error = QStringLiteral("Could not create the schema in %1: %2").arg(path, _db.error());
        close();
        return error;
    }
    _fresh = true;
    qCInfo(lcItemStore) << "Recreated" << path << "store uuid" << _storeUuid;
    return {};
}

void ItemStore::close()
{
    _db.close();
    _storeUuid.clear();
    _fresh = false;
    _inTransaction = false;
    _transactionFailed = false;
    _lastSeq = -1;
}

bool ItemStore::isFresh() const
{
    return _fresh;
}

QString ItemStore::storeUuid() const
{
    return _storeUuid;
}

qint64 ItemStore::currentSeq() const
{
    return _lastSeq;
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
    _transactionFailed = false;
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
    _transactionFailed = false;
    return true;
}

void ItemStore::rollbackTransaction()
{
    if (!_inTransaction) {
        return;
    }
    _inTransaction = false;
    _transactionFailed = false;
    if (!_db.isOpen()) {
        return;
    }
    // SqlDatabase has no rollback. Fails harmlessly when SQLite already rolled back after an error.
    {
        SqlQuery query(_db);
        if (!prepare(query, QByteArrayLiteral("ROLLBACK")) || !run(query)) {
            qCWarning(lcItemStore) << "Could not roll back:" << query.error();
        }
    }
    // the sequence numbers taken in the transaction are given back
    reloadSeq();
}

bool ItemStore::prepare(SqlQuery &query, const QByteArray &sql)
{
    // 0 is SQLITE_OK; sqlite3.h is not on the plugin's include path.
    // Unlike SqlQuery::prepare() without allow_failure, a failure is returned, not fatal.
    if (query.prepare(sql, /*allow_failure=*/true) != 0) {
        qCWarning(lcItemStore) << "Could not prepare" << sql << query.error();
        statementFailed();
        return false;
    }
    return true;
}

SqlQuery::NextResult ItemStore::step(SqlQuery &query)
{
    const auto next = query.next();
    if (!next.ok) {
        statementFailed();
    }
    return next;
}

bool ItemStore::run(SqlQuery &query)
{
    if (!query.exec()) {
        statementFailed();
        return false;
    }
    return true;
}

void ItemStore::statementFailed()
{
    /*
     * SQLite may have rolled the whole transaction back (I/O, NOMEM, FULL): later
     * statements would run in autocommit. Whether it did can't be asked without
     * sqlite3.h (sqlite3_get_autocommit), so any failed statement, read or write,
     * fails the caller's Transaction.
     */
    if (_inTransaction && !_transactionFailed) {
        qCWarning(lcItemStore) << "A statement failed: the transaction fails";
        _transactionFailed = true;
    }
}

bool ItemStore::readItems(SqlQuery &query, QList<StoredItem> *out)
{
    while (true) {
        const auto next = step(query);
        if (!next.ok) {
            return false;
        }
        if (!next.hasData) {
            return true;
        }
        out->append(readItem(query));
    }
}

std::optional<QStringList> ItemStore::readStrings(SqlQuery &query)
{
    QStringList out;
    while (true) {
        const auto next = step(query);
        if (!next.ok) {
            return {};
        }
        if (!next.hasData) {
            return out;
        }
        out.append(query.stringValue(0));
    }
}

bool ItemStore::setPragmas()
{
    SqlQuery journalMode(_db);
    if (!prepare(journalMode, QByteArrayLiteral("PRAGMA journal_mode=WAL"))) {
        return false;
    }
    const auto next = step(journalMode);
    if (!next.ok) {
        return false;
    }
    if (!next.hasData || journalMode.stringValue(0).compare(QLatin1String("wal"), Qt::CaseInsensitive) != 0) {
        qCWarning(lcItemStore) << "Could not switch to WAL, journal mode is" << (next.hasData ? journalMode.stringValue(0) : QString());
    }

    SqlQuery synchronous(_db);
    return prepare(synchronous, QByteArrayLiteral("PRAGMA synchronous=NORMAL")) && step(synchronous).ok;
}

bool ItemStore::createSchema()
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return false;
    }
    for (const auto &sql : createSchemaSql) {
        SqlQuery query(_db);
        if (!prepare(query, sql) || !run(query)) {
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
    if (!run(insert) || !transaction.commit()) {
        return false;
    }
    _storeUuid = uuid;
    _lastSeq = 0;
    return true;
}

bool ItemStore::migrate(qint64 version)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return false;
    }
    if (version < 2) {
        SqlQuery create(_db);
        if (!prepare(create, createUploadsSql) || !run(create)) {
            return false;
        }
    }
    SqlQuery update(_db);
    if (!prepare(update, QByteArrayLiteral("UPDATE meta SET schema_version = ?1"))) {
        return false;
    }
    update.bindValue(1, SchemaVersion);
    if (!run(update) || !transaction.commit()) {
        return false;
    }
    qCInfo(lcItemStore) << "Migrated the schema from version" << version << "to" << SchemaVersion;
    return true;
}

ItemStore::MetaState ItemStore::loadMeta(qint64 *schemaVersion)
{
    SqlQuery query(_db);
    if (query.prepare(QByteArrayLiteral("SELECT store_uuid, schema_version FROM meta"), /*allow_failure=*/true) != 0) {
        qCWarning(lcItemStore) << "Could not read the store metadata:" << query.error();
        // 1 is SQLITE_ERROR: the table doesn't have these columns. Anything else (busy, I/O) is no verdict on the file.
        return query.errorId() == 1 ? MetaState::Unreadable : MetaState::Error;
    }
    const auto next = step(query);
    if (!next.ok) {
        return MetaState::Error;
    }
    if (!next.hasData) {
        qCWarning(lcItemStore) << "No store metadata row";
        return MetaState::Unreadable;
    }
    const QString uuid = query.stringValue(0);
    const auto version = static_cast<qint64>(query.int64Value(1));
    if (uuid.isEmpty() || version < 1) {
        qCWarning(lcItemStore) << "Invalid store metadata:" << uuid << version;
        return MetaState::Unreadable;
    }
    _storeUuid = uuid;
    *schemaVersion = version;
    return MetaState::Ok;
}

qint64 ItemStore::takeSeq()
{
    SqlQuery select(_db);
    if (!prepare(select, QByteArrayLiteral("SELECT next_seq FROM meta"))) {
        return -1;
    }
    const auto next = step(select);
    if (!next.ok || !next.hasData) {
        return -1;
    }
    const auto seq = static_cast<qint64>(select.int64Value(0));

    SqlQuery update(_db);
    if (!prepare(update, QByteArrayLiteral("UPDATE meta SET next_seq = ?1"))) {
        return -1;
    }
    update.bindValue(1, seq + 1);
    if (!run(update)) {
        return -1;
    }
    _lastSeq = seq;
    return seq;
}

void ItemStore::reloadSeq()
{
    _lastSeq = -1;
    if (!_db.isOpen()) {
        return;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT next_seq - 1 FROM meta"))) {
        return;
    }
    const auto next = step(query);
    if (next.ok && next.hasData) {
        _lastSeq = static_cast<qint64>(query.int64Value(0));
    }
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
    const auto next = step(query);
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
    // ids are live rows: a row that is already deleted must not take a seq (the anchor would move with nothing to report)
    int count = 0;
    for (const auto &id : ids) {
        const qint64 seq = takeSeq();
        if (seq < 0) {
            return -1;
        }
        SqlQuery query(_db);
        // a tombstoned directory is unlisted: if it is revived, its children are listed again
        if (!prepare(query,
                QByteArrayLiteral("UPDATE items SET deleted = 1, change_seq = ?1, children_etag = NULL, materialized = 0 WHERE id = ?2 AND deleted = 0"))) {
            return -1;
        }
        query.bindValue(1, seq);
        query.bindValue(2, id);
        if (!run(query)) {
            return -1;
        }
        count += query.numRowsAffected();
    }
    return count;
}

std::optional<QStringList> ItemStore::liveSubtreeIds(const QString &id)
{
    if (!_db.isOpen()) {
        return {};
    }
    SqlQuery query(_db);
    // the walk goes through tombstones, so that no live descendant is left behind
    if (!prepare(query,
            QByteArrayLiteral(SUBTREE_CTE("") "SELECT items.id FROM items JOIN subtree ON items.id = subtree.id WHERE items.deleted = 0 ORDER BY items.id"))) {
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

QList<StoredItem> ItemStore::children(const QString &parentId, const QString &afterId, int limit)
{
    QList<StoredItem> out;
    if (!_db.isOpen()) {
        return out;
    }
    SqlQuery query(_db);
    // a null afterId binds NULL: COALESCE makes it the first page too
    if (!prepare(query,
            QByteArrayLiteral("SELECT " ITEM_COLUMNS " FROM items WHERE parent_id = ?1 AND deleted = 0 AND id > COALESCE(?2, '') ORDER BY id LIMIT ?3"))) {
        return out;
    }
    query.bindValue(1, parentId);
    query.bindValue(2, afterId);
    query.bindValue(3, limit);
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
    const auto next = step(query);
    if (!next.ok || !next.hasData) {
        return {};
    }
    return readItem(query);
}

QList<StoredItem> ItemStore::workingSet(const QString &afterId, int limit)
{
    QList<StoredItem> out;
    if (!_db.isOpen()) {
        return out;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT " ITEM_COLUMNS " FROM items WHERE deleted = 0 AND id > COALESCE(?1, '') ORDER BY id LIMIT ?2"))) {
        return out;
    }
    query.bindValue(1, afterId);
    query.bindValue(2, limit);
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

    const bool wireVisible = !existing || existing->deleted || isWireVisibleChange(*existing, item);
    if (!wireVisible && serverColumnsEqual(*existing, item)) {
        // nothing changed at all
        return transaction.commit() ? 0 : -1;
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
        // the local columns are kept, a tombstone is revived (and stays unlisted)
        if (!prepare(query,
                QByteArrayLiteral("UPDATE items SET space_id = ?2, parent_id = ?3, name = ?4, is_dir = ?5, size = ?6, mtime = ?7, etag = ?8,"
                                  " checksum = ?9, perms = ?10, shared = ?11, change_seq = ?12,"
                                  " children_etag = CASE WHEN deleted != 0 THEN NULL ELSE children_etag END, deleted = 0 WHERE id = ?1"))) {
            return -1;
        }
    } else {
        // a directory's etag, size or mtime: stored, but no change for the extension
        if (!prepare(query, QByteArrayLiteral("UPDATE items SET space_id = ?2, parent_id = ?3, name = ?4, is_dir = ?5, size = ?6, mtime = ?7, etag = ?8,"
                                              " checksum = ?9, perms = ?10, shared = ?11 WHERE id = ?1"))) {
            return -1;
        }
    }

    query.bindValue(1, item.id);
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
    if (wireVisible) {
        query.bindValue(12, seq);
    }
    if (!run(query) || !transaction.commit()) {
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
        return transaction.commit() ? 0 : -1;
    }
    const qint64 seq = takeSeq();
    if (seq < 0) {
        return -1;
    }
    SqlQuery query(_db);
    // a tombstoned directory is unlisted: if it is revived, its children are listed again
    if (!prepare(query, QByteArrayLiteral("UPDATE items SET deleted = 1, change_seq = ?1, children_etag = NULL, materialized = 0 WHERE id = ?2"))) {
        return -1;
    }
    query.bindValue(1, seq);
    query.bindValue(2, id);
    if (!run(query) || !transaction.commit()) {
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
    const auto ids = liveSubtreeIds(id);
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
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return false;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("UPDATE items SET children_etag = ?1 WHERE id = ?2"))) {
        return false;
    }
    query.bindValue(1, etag);
    query.bindValue(2, id);
    if (!run(query)) {
        return false;
    }
    const bool found = query.numRowsAffected() > 0;
    return transaction.commit() && found;
}

bool ItemStore::setMaterialized(const QSet<QString> &ids)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return false;
    }
    SqlQuery clear(_db);
    if (!prepare(clear, QByteArrayLiteral("UPDATE items SET materialized = 0 WHERE materialized != 0")) || !run(clear)) {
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
        if (!run(set)) {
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
        return transaction.commit() ? 0 : -1;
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
    if (!run(query) || !transaction.commit()) {
        return -1;
    }
    return seq;
}

QByteArray ItemStore::currentAnchor()
{
    if (_lastSeq < 0) {
        return {};
    }
    return _storeUuid.toUtf8() + '|' + QByteArray::number(_lastSeq);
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
    const auto metaNext = step(meta);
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
        const auto next = step(pins);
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
    const auto next = step(hydration);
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

QList<StoredItem> ItemStore::subtreeChangedAfter(const QString &id, qint64 seq)
{
    QList<StoredItem> out;
    if (!_db.isOpen()) {
        return out;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral(SUBTREE_CTE(" AND items.deleted = 0") "SELECT " ITEM_COLUMNS " FROM items WHERE id IN (SELECT id FROM subtree)"
                                                                                " AND change_seq > ?2 ORDER BY change_seq"))) {
        return out;
    }
    query.bindValue(1, id);
    query.bindValue(2, seq);
    readItems(query, &out);
    return out;
}

int ItemStore::touch(const QStringList &ids)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return -1;
    }
    int count = 0;
    for (const auto &id : ids) {
        const qint64 seq = takeSeq();
        if (seq < 0) {
            return -1;
        }
        SqlQuery query(_db);
        if (!prepare(query, QByteArrayLiteral("UPDATE items SET meta_rev = meta_rev + 1, change_seq = ?1 WHERE id = ?2 AND deleted = 0"))) {
            return -1;
        }
        query.bindValue(1, seq);
        query.bindValue(2, id);
        if (!run(query)) {
            return -1;
        }
        count += query.numRowsAffected();
    }
    return transaction.commit() ? count : -1;
}

bool ItemStore::upsertSpace(const SpaceRow &row)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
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
    return run(query) && transaction.commit();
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
    SqlQuery removeUploads(_db);
    if (!run(remove) || !prepare(removeUploads, QByteArrayLiteral("DELETE FROM uploads WHERE space_id = ?1"))) {
        return false;
    }
    removeUploads.bindValue(1, spaceId);
    return run(removeUploads) && transaction.commit();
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
    const auto next = step(query);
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
        const auto next = step(query);
        if (!next.ok) {
            return {};
        }
        if (!next.hasData) {
            return out;
        }
        out.append(readSpace(query));
    }
}

std::optional<UploadRow> ItemStore::upload(const QString &spaceId, const QString &parentId, const QString &name)
{
    if (!_db.isOpen()) {
        return {};
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("SELECT " UPLOAD_COLUMNS " FROM uploads WHERE space_id = ?1 AND parent_id = ?2 AND name = ?3"))) {
        return {};
    }
    query.bindValue(1, spaceId);
    query.bindValue(2, parentId);
    query.bindValue(3, name);
    const auto next = step(query);
    if (!next.ok || !next.hasData) {
        return {};
    }
    return readUpload(query);
}

bool ItemStore::saveUpload(const UploadRow &row)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return false;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("INSERT OR REPLACE INTO uploads (" UPLOAD_COLUMNS ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)"))) {
        return false;
    }
    // the text columns are NOT NULL, and a null QString binds as NULL
    const auto text = [](const QString &value) { return value.isNull() ? QStringLiteral("") : value; };
    query.bindValue(1, text(row.spaceId));
    query.bindValue(2, text(row.parentId));
    query.bindValue(3, text(row.name));
    query.bindValue(4, row.size);
    query.bindValue(5, row.mtime);
    query.bindValue(6, text(QString::fromUtf8(row.checksum)));
    query.bindValue(7, text(QString::fromUtf8(row.uploadUrl.toEncoded())));
    query.bindValue(8, row.offset);
    query.bindValue(9, row.created);
    query.bindValue(10, row.expires);
    query.bindValue(11, row.resumes);
    query.bindValue(12, row.restarted ? 1 : 0);
    return run(query) && transaction.commit();
}

bool ItemStore::removeUpload(const QString &spaceId, const QString &parentId, const QString &name)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return false;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("DELETE FROM uploads WHERE space_id = ?1 AND parent_id = ?2 AND name = ?3"))) {
        return false;
    }
    query.bindValue(1, spaceId);
    query.bindValue(2, parentId);
    query.bindValue(3, name);
    return run(query) && transaction.commit();
}

int ItemStore::pruneUploads(qint64 now)
{
    ImplicitTransaction transaction(*this);
    if (!transaction.ok()) {
        return -1;
    }
    SqlQuery query(_db);
    if (!prepare(query, QByteArrayLiteral("DELETE FROM uploads WHERE expires <= ?1"))) {
        return -1;
    }
    query.bindValue(1, now);
    if (!run(query)) {
        return -1;
    }
    const int count = query.numRowsAffected();
    return transaction.commit() ? count : -1;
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
    const auto next = step(select);
    if (!next.ok || !next.hasData) {
        return -1;
    }
    const int count = select.intValue(0);
    const auto maxSeq = static_cast<qint64>(select.int64Value(1));
    if (count == 0) {
        return transaction.commit() ? 0 : -1;
    }

    SqlQuery remove(_db);
    if (!prepare(remove, QByteArrayLiteral("DELETE FROM items WHERE deleted != 0 AND change_seq < ?1"))) {
        return -1;
    }
    remove.bindValue(1, belowSeq);
    SqlQuery horizon(_db);
    if (!run(remove) || !prepare(horizon, QByteArrayLiteral("UPDATE meta SET pruned_seq = MAX(pruned_seq, ?1)"))) {
        return -1;
    }
    horizon.bindValue(1, maxSeq);
    if (!run(horizon) || !transaction.commit()) {
        return -1;
    }
    return count;
}
