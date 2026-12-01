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
 * takes the next sequence number. Wire-visible are the server columns plus pin,
 * metaRev and deleted; childrenEtag and materialized are not, and neither is a
 * change of a directory's etag alone (a directory's etag is part of no item
 * version, see itemconversion.h).
 *
 * Write methods outside a Transaction run in their own implicit transaction.
 * Methods returning a sequence number return the new change_seq, 0 when nothing
 * wire-visible changed, and -1 on a database error.
 */
class ItemStore
{
public:
    /** RAII transaction: commit() or the destructor issues ROLLBACK.
     *
     * Not nestable; one at a time per store.
     */
    class Transaction
    {
    public:
        explicit Transaction(ItemStore &store);
        ~Transaction();

        /// Commits; false on a database error (the transaction is then rolled back).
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
     * A file that fails the integrity check is deleted and recreated by
     * SqlDatabase; the store is then fresh (isFresh()) with a new store uuid.
     */
    [[nodiscard]] Result<void, QString> open(const QString &path);
    void close();

    /// The last open() created a new database (new store uuid; all old anchors are expired).
    bool isFresh() const;
    QString storeUuid() const;

    // Reads

    std::optional<StoredItem> item(const QString &id, bool includeDeleted = false);
    /// Non-deleted children ordered by name, for paging.
    QList<StoredItem> children(const QString &parentId, int offset, int limit);
    /// The non-deleted child with exactly this name.
    std::optional<StoredItem> childByName(const QString &parentId, const QString &name);
    /// All non-deleted items in a stable order, for paging.
    QList<StoredItem> workingSet(int offset, int limit);

    // Writes

    /** Inserts or updates the server columns of item.
     *
     * For an existing row the local columns are kept, except that deleted is
     * cleared; a new row gets the local column defaults. Takes a new change_seq
     * only when a wire-visible field changed (also: a tombstone revived). A
     * directory whose etag alone changed is stored and returns 0.
     * Returns the sequence number, see the class documentation.
     */
    qint64 upsert(const StoredItem &item);
    /// Marks one item deleted. Returns the sequence number (0: already deleted or unknown).
    qint64 tombstone(const QString &id);
    /// Marks id and all its descendants deleted; returns the number of rows tombstoned, -1 on error.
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

    // Spaces

    bool upsertSpace(const SpaceRow &row);
    bool removeSpace(const QString &spaceId);
    std::optional<SpaceRow> space(const QString &spaceId);
    QList<SpaceRow> spaces();

    // Maintenance

    /// Deletes tombstones with change_seq < belowSeq; anchors before that answer expired. Returns the count, -1 on error.
    int pruneTombstones(qint64 belowSeq);

private:
    /// Joins the caller's Transaction, or runs a write in its own.
    class ImplicitTransaction;

    bool beginTransaction();
    bool commitTransaction();
    void rollbackTransaction();

    bool setPragmas();
    bool createSchema();
    bool loadMeta(qint64 *schemaVersion);

    /// The next change_seq, taken; -1 on error. Call inside a transaction.
    qint64 takeSeq();
    /// The last change_seq taken; -1 on error.
    qint64 lastSeq();
    /// false on a database error; out is nullopt for an unknown id.
    bool loadItem(const QString &id, bool includeDeleted, std::optional<StoredItem> *out);
    /// Tombstones the rows with these ids, one change_seq each; the count, -1 on error.
    int tombstoneIds(const QStringList &ids);
    /// The ids of the subtree rooted at id (id included); nullopt on error.
    std::optional<QStringList> subtreeIds(const QString &id, bool includeDeleted);

    SqlDatabase _db;
    QString _storeUuid;
    bool _fresh = false;
    bool _inTransaction = false;
};

} // namespace OCC::FileProvider
