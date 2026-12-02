// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "common/ownsql.h"
#include "common/pinstate.h"
#include "common/result.h"
#include "common/vfs.h"

#include <QByteArray>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <optional>

class TestItemStore;

namespace OCC::FileProvider {

/** One row of the items table.
 *
 * Columns are split in two groups:
 * - server columns: spaceId, parentId, name, isDir, size, mtime, etag, checksum, perms, shared;
 * - local columns: childrenEtag, materialized, pin, metaRev, changeSeq, deleted.
 */
struct StoredItem
{
    /// oc:id
    QString id;
    QString spaceId;
    /// rootContainerId() for Space roots
    QString parentId;
    QString name;
    bool isDir = false;
    qint64 size = 0;
    /// seconds since the epoch
    qint64 mtime = 0;
    QString etag;
    /// The best checksum header from oc:checksums ("SHA1:..."), empty if none
    QByteArray checksum;
    /// The oc:permissions string
    QString perms;
    bool shared = false;
    /// The directory's etag when its children were last listed; null = never listed
    QString childrenEtag;
    /// The extension holds this item's contents
    bool materialized = false;
    PinState pin = PinState::Inherited;
    /// Local counter, part of the metadata version
    qint64 metaRev = 0;
    /// Sequence number of the last wire-visible change
    qint64 changeSeq = 0;
    /// Tombstone
    bool deleted = false;
};

/// One row of the spaces table.
struct SpaceRow
{
    QString spaceId;
    QString rootItemId;
    QUrl davUrl;
    /** The top-level name shown in Finder, unique within the domain.
     *
     * The Space root row has name == folderName and parentId == rootContainerId(),
     * both set by SpaceService::start() from this row; the server's name for the
     * root is never stored. Scanner and listing code update only the root row's
     * etag, perms and children_etag, building the upsert from the existing row,
     * not from the RemoteItem. DomainController owns folderName uniqueness and
     * writes this row before constructing the SpaceService.
     */
    QString folderName;
    /// The Space root's etag at the end of the last complete scan; empty = never scanned
    QString lastRootEtag;
};

/** One row of the uploads table: a resumable (TUS) upload the server holds part of.
 *
 * (spaceId, parentId, name) is the key: one upload per target. With size, mtime and checksum it is
 * the upload's fingerprint, which tells whether a later upload sends the same content to the same place.
 */
struct UploadRow
{
    QString spaceId;
    QString parentId;
    QString name;
    qint64 size = 0;
    /// seconds since the epoch, as sent with the upload
    qint64 mtime = 0;
    /// the transmission checksum header ("SHA1:..."), empty if none
    QByteArray checksum;
    QUrl uploadUrl;
    /// the highest offset the server confirmed
    qint64 offset = 0;
    /// seconds since the epoch when the server created the upload
    qint64 created = 0;
    /// seconds since the epoch from which the upload isn't resumed (TransferManager: created plus its lifetime, or the server's Upload-Expires if earlier)
    qint64 expires = 0;
    /// resumes since the offset last advanced
    int resumes = 0;
    /// the upload was started over once after too many resumes without progress
    bool restarted = false;
};

/// The answer to changesSince().
struct ChangeBatch
{
    /// The anchor is foreign (other store_uuid) or older than the pruned tombstones: re-enumerate.
    bool expired = false;
    QList<StoredItem> updated;
    QStringList deletedIds;
    QByteArray newAnchor;
    bool moreComing = false;
};

/** The File Provider item metadata of one account (plan §2.3).
 *
 * One SQLite file per account on SqlDatabase/SqlQuery, at
 * <ConfigFile::configPath()>fileprovider/<accountUuid without braces>/items.db,
 * i.e. accountDataDir(uuid) + "items.db" (fptypes.h). ItemStore never computes
 * that path: the caller passes it to open().
 *
 * Main-thread only; not thread-safe (SQLite opened NOMUTEX).
 *
 * Sync anchors are "<store_uuid>|<change_seq>". Every wire-visible change
 * takes the next sequence number. Wire-visible are:
 * - files: the server columns plus pin, metaRev and deleted;
 * - directories: name, parentId, perms, shared, isDir, pin, metaRev and deleted.
 *   A directory's etag, size and mtime are stored but never take a sequence
 *   number (they change with everything below it; toItem() sends size 0 and the
 *   stored mtime best-effort, see itemconversion.h).
 * childrenEtag and materialized are never wire-visible.
 *
 * A tombstoned or revived directory is unlisted: tombstoning clears children_etag
 * (and materialized) on every row it tombstones, and an upsert that revives a
 * tombstone leaves children_etag NULL, so its children are listed again.
 *
 * Write methods outside a Transaction run in their own implicit transaction.
 * Methods returning a sequence number return the new change_seq, 0 when nothing
 * wire-visible changed, and -1 on a database error.
 *
 * Paging is keyset paging on id: children() and workingSet() return the rows
 * with id > afterId in id order, so a row deleted between two pages shifts
 * nothing. See encodePageToken() in fptypes.h.
 */
class ItemStore
{
public:
    /** RAII transaction: commit() or the destructor issues ROLLBACK.
     *
     * Not nestable; one at a time per store. After a failed statement inside it,
     * read or write (SQLite may already have rolled back), every further write is refused
     * (-1 / false) until the Transaction ends, and commit() rolls back and
     * returns false: nothing of the transaction persists.
     */
    class Transaction
    {
    public:
        explicit Transaction(ItemStore &store);
        ~Transaction();

        /// Commits; false on a database error or an earlier failed write (the transaction is then rolled back).
        [[nodiscard]] bool commit();

        Q_DISABLE_COPY_MOVE(Transaction)

    private:
        ItemStore &_store;
        bool _active = false;
    };

    ItemStore();
    ~ItemStore();

    Q_DISABLE_COPY_MOVE(ItemStore)

    // Lifecycle

    /** Opens or creates the store at path, creating or migrating the schema.
     *
     * The store is recreated fresh (isFresh(), new store uuid) when:
     * - the file fails the integrity check (SqlDatabase deletes it);
     * - its schema version is newer than this build supports, or its meta row
     *   is unreadable: the file and its -wal and -shm are deleted.
     * An older schema version is migrated in place (v1 → v2 adds the uploads
     * table), keeping the store uuid and every row. Any other failure (cannot
     * create the directory, I/O error, locked database) returns the error and
     * deletes nothing.
     */
    [[nodiscard]] Result<void, QString> open(const QString &path);
    void close();

    /// The last open() created a new database (new store uuid; all old anchors are expired).
    bool isFresh() const;
    QString storeUuid() const;
    /// The last change_seq taken (the one in currentAnchor()); -1 when not open.
    qint64 currentSeq() const;

    // Reads

    std::optional<StoredItem> item(const QString &id, bool includeDeleted = false);
    /// Non-deleted children with id > afterId, ordered by id; empty afterId = first page. limit < 0: all.
    QList<StoredItem> children(const QString &parentId, const QString &afterId, int limit);
    /// The non-deleted child with exactly this name.
    std::optional<StoredItem> childByName(const QString &parentId, const QString &name);
    /// All non-deleted items with id > afterId, ordered by id; empty afterId = first page. limit < 0: all.
    QList<StoredItem> workingSet(const QString &afterId, int limit);

    // Writes

    /** Inserts or updates the server columns of item.
     *
     * For an existing row the local columns are kept, except that deleted is
     * cleared and a revived tombstone keeps children_etag NULL (a tombstoned or
     * revived directory is unlisted); a new row gets the local column defaults. Takes a new change_seq
     * only when a wire-visible field changed (also: a tombstone revived). A
     * directory whose etag, size or mtime alone changed is stored and returns 0.
     * Returns the sequence number, see the class documentation.
     */
    qint64 upsert(const StoredItem &item);
    /// Marks one item deleted, clearing its children_etag and materialized. Returns the sequence number (0: already deleted or unknown).
    qint64 tombstone(const QString &id);
    /** Marks id and all its descendants deleted, one change_seq per row actually tombstoned.
     *
     * Each tombstoned row's children_etag and materialized are cleared.
     *
     * Walks through rows that are already tombstoned. Returns the number of rows tombstoned, -1 on error.
     */
    int tombstoneSubtree(const QString &id);
    /// Records the etag the directory's children were listed at. Not wire-visible.
    bool setChildrenEtag(const QString &id, const QString &etag);
    /** Replaces the whole materialised set, store-wide. Not wire-visible.
     *
     * Called only by DomainController, after accumulating materializedItemsChanged
     * batches until isLastBatch.
     */
    bool setMaterialized(const QSet<QString> &ids);
    /// Sets the pin, bumps meta_rev and takes a new change_seq. Returns the sequence number.
    qint64 setPin(const QString &id, PinState pin);

    // Anchors and queries

    QByteArray currentAnchor();
    /** Changes of the working set (all items) after anchor, at most limit, ordered by change_seq.
     *
     * newAnchor is the anchor to continue from. Other containers have no change
     * enumeration (the backend answers them SyncAnchorExpired).
     */
    ChangeBatch changesSince(const QByteArray &anchor, int limit);
    /// Path relative to the item's Space root ("" for the root itself), nullopt for unknown ids.
    std::optional<QString> relativePath(const QString &id);
    /// The Space an item belongs to, empty for unknown ids.
    QString spaceIdFor(const QString &id);
    /// Availability of id's subtree from materialized and pin.
    Vfs::AvailabilityResult subtreeAvailability(const QString &id);
    /// Ids of the materialised, non-deleted items in id's subtree, id included.
    QStringList materializedDescendants(const QString &id);
    /// The non-deleted items of id's subtree, id included (the walk stops at tombstones), whose change_seq is above seq, by change_seq.
    QList<StoredItem> subtreeChangedAfter(const QString &id, qint64 seq);

    /** Takes a new change_seq for each of these non-deleted items and bumps its meta_rev, so that the change feed sends it again
     * (e.g. after the system dropped an item the store still has). Unknown and deleted ids are skipped. Returns the count, -1 on error.
     */
    int touch(const QStringList &ids);

    // Spaces

    bool upsertSpace(const SpaceRow &row);
    /// Removes the Space's row and its upload rows, and tombstones its items (see itemstore.cpp).
    bool removeSpace(const QString &spaceId);
    std::optional<SpaceRow> space(const QString &spaceId);
    QList<SpaceRow> spaces();

    // Uploads: not wire-visible, no change_seq

    /// The row of this target; nullopt when there is none or on a database error.
    std::optional<UploadRow> upload(const QString &spaceId, const QString &parentId, const QString &name);
    /// Inserts the row, or replaces the one of the same target.
    bool saveUpload(const UploadRow &row);
    /// Removes the row of this target; true also when there was none.
    bool removeUpload(const QString &spaceId, const QString &parentId, const QString &name);
    /// Deletes the rows whose expires is at or before now (seconds since the epoch), every Space's. Returns the count, -1 on error.
    int pruneUploads(qint64 now);

    // Maintenance

    /// Deletes tombstones with change_seq < belowSeq; anchors before that answer expired. Returns the count, -1 on error.
    int pruneTombstones(qint64 belowSeq);

private:
    friend class ::TestItemStore;

    /// Joins the caller's Transaction, or runs a write in its own.
    class ImplicitTransaction;
    enum class MetaState { Ok, Unreadable, Error };

    bool beginTransaction();
    bool commitTransaction();
    void rollbackTransaction();

    /// Statement wrappers: a failure fails the current Transaction (statementFailed()).
    bool prepare(SqlQuery &query, const QByteArray &sql);
    SqlQuery::NextResult step(SqlQuery &query);
    bool run(SqlQuery &query);
    void statementFailed();
    /// Appends every row of an executed SELECT of the item columns to out; false on a database error.
    bool readItems(SqlQuery &query, QList<StoredItem> *out);
    /// The first column of every row; nullopt on a database error.
    std::optional<QStringList> readStrings(SqlQuery &query);

    Result<void, QString> openDatabase(const QString &path);
    Result<void, QString> recreate(const QString &path);
    bool setPragmas();
    bool createSchema();
    /// Migrates the schema from version in place, in one transaction.
    bool migrate(qint64 version);
    MetaState loadMeta(qint64 *schemaVersion);

    /// The next change_seq, taken; -1 on error. Call inside a transaction.
    qint64 takeSeq();
    /// Re-reads the cached last change_seq from the database (after a rollback).
    void reloadSeq();
    /// false on a database error; out is nullopt for an unknown id.
    bool loadItem(const QString &id, bool includeDeleted, std::optional<StoredItem> *out);
    /// Tombstones the rows with these ids, one change_seq each; the count, -1 on error.
    int tombstoneIds(const QStringList &ids);
    /// The live ids of the subtree rooted at id (id included), walking through tombstones; nullopt on error.
    std::optional<QStringList> liveSubtreeIds(const QString &id);

    SqlDatabase _db;
    QString _storeUuid;
    bool _fresh = false;
    bool _inTransaction = false;
    /// A write failed inside the current Transaction.
    bool _transactionFailed = false;
    /// The last change_seq taken, cached for the const currentSeq().
    qint64 _lastSeq = -1;
};

} // namespace OCC::FileProvider
