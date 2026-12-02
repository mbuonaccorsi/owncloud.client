// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "itemstore.h"
#include "remotelisting.h"
#include "spaceservice.h"

#include <QMap>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>

class ExcludedFiles;

namespace OCC {
class Account;
}

namespace OCC::FileProvider {

class FileProviderHost;
class RemoteChangeScanner;
class TransferManager;

/** The backend of one Space: the read path (plan §4.2-§4.4), the write path (§4.5, §4.7) and
 * remote change detection (§4.3).
 *
 * DomainController's SpaceService unless a SpaceServiceFactory is set; constructed after the
 * SpaceRow was written. Serves only the calls routed to it (spaceservice.h). A NoSuchItem reply
 * names the item of the request as missing (Error::missingId), unless said otherwise below.
 * writable() is true: capabilities come from the stored perms (itemconversion.h).
 *
 * - start(): a depth-0 listing of the Space root; the root row gets parentId rootContainerId()
 *   and name SpaceRow::folderName (ruling 12), the Space row its rootItemId.
 * - itemForIdentifier(): from the store, no network.
 * - enumerateItems(): the first page lists the directory (depth 1) and applies it in one
 *   transaction (applyListings(), remotechangescanner.h: name clashes withheld, children no
 *   longer listed tombstoned, children_etag recorded; skipped when the directory's children_etag
 *   or live state changed while it was listed; when a listed child directory has changes no scan
 *   walked yet, the directory's children_etag stays and a scan is requested; rows written while it
 *   was listed, e.g. by a write, are left alone and the store is served); every page is then served from the store
 *   in keyset pages of pageSize() (fptypes.h page tokens; later pages use no network). A first
 *   page whose listing changed the store signals the working set; so does the last page when the
 *   store's seq moved since the first page was served.
 *   Enumerating a file answers the file itself.
 * - fetchContents(): downloads the current version (requestedVersion is not enforced). When the
 *   download's etag equals the stored one the row is left alone (the transmission checksum is
 *   never stored); otherwise a depth-0 listing refreshes the row and the reply is that row.
 *   404 tombstones the item, replies NoSuchItem and signals the working set (plan §4.4).
 *   A 404 on a directory listing (enumerateItems) replies NoSuchItem and requests a scan, but
 *   tombstones nothing: the directory may have been renamed or moved.
 * - requestScan(): one RemoteChangeScanner pass at a time; a trigger during a pass, before
 *   start() succeeded or while not Online queues exactly one follow-up, as does a pass whose
 *   commit skipped what changed while it walked (RemoteChangeScanner::followUpNeeded()). A pass
 *   that took a change_seq signals the working set. A pass that failed (any error but
 *   NotAuthenticated, which waits for the host state) schedules a retry scan with backoff
 *   (retryBackoff(): 30 s, doubling, capped at 300 s), since nothing else would trigger one on a
 *   quiet Space; any pass starting cancels the pending retry, a complete pass resets the backoff,
 *   stop() cancels it. stateChanged(): Busy when a pass walks, then Idle,
 *   Offline (ServerUnreachable, NotAuthenticated) or Error, emitted on transitions only.
 *   Every fullPassInterval() (6 h) one pass is a full one (RemoteChangeScanner::start(): etags ignored, every listed
 *   directory listed), against a server whose etags didn't propagate (plan risk 6); it stays due until one ends without
 *   error (what its guards skipped is left to the normal follow-up).
 * - setHostState(): while not Online every new request fails with ServerUnreachable
 *   (NotAuthenticated when SignedOut) and scans wait. Leaving Online ends every request in flight
 *   (listings, transfers, writes) with that error, and a running scan pass, which runs again once Online.
 *
 * Writes (plan §4.5, §4.7; conflictpolicy.h decides, this class gathers the facts). A write needs
 * start() to have succeeded (else ServerUnreachable). The descriptor is closed on every path before
 * the completion runs; each upload gets a dup() of it, so that a conflict copy or a re-creation can
 * send the content again. remainingFields is always 0. After every successful MKCOL, PUT or MOVE a
 * depth-0 listing of the item gives the row that is stored and replied (ruling 13): a PUT whose
 * listing has another etag replies shouldFetchContent; a failed listing replies a row built from
 * the reply headers (empty checksum), which is stored too. Uploads are resumable (TransferManager::setResumeStore() at
 * start(), the target's parent id with every upload): a TUS upload may complete without an etag (oCIS), then the
 * checksum it sent is compared with the listing's oc:checksums of the same type: equal → the server has what was sent;
 * different, or no checksum of that type to compare → an edit is replied with shouldFetchContent, as for another etag; a
 * create the upload named no item for takes the collision path (ruling 6a: the local bytes under a conflict name; without
 * a checksum to compare, equal size and mtime count as the same). A folder
 * that MKCOL created gets the MKCOL's etag as its children_etag (it is listed: empty; without one, a mark that no etag
 * equals), so that scans walk it and a recursive delete of it checks what others put in it. Storing a row tombstones any other live
 * row of its directory with the same name (the server has this one there now), so no two live rows
 * share a (parent, name).
 * The working set is signalled only when rows other than the replied item changed.
 * No write replies FilenameCollision (ruling 6a): the system answers it by renaming the item it
 * names, the server's, which may be another user's. A name the server has is resolved on the new
 * item: it takes conflictFileName() of the name (each listed first, as for every conflict copy: an
 * item there → the next numbered one, a file there with the local content → adopted; at most
 * MaxNameTakenRetries + 1 names, then CannotSynchronize) and the reply is that item, whose
 * name differs from the request, so the system renames the local item. After a successful reply
 * the server's item that has the name is listed again, stored and the working set signalled (gone
 * or replaced: a scan), so that the system learns it once the local item has its new name; after a
 * failed one nothing is announced.
 * - createItem(): names that are empty, "." or "..", contain "/", or that isExcludedName()
 *   matches → ExcludedFromSync, no server call. A directory: MKCOL; 405 (the name exists) → the
 *   server's item decides (two directories merge: adopt it; a file → MKCOL under a conflict name).
 *   A file: a depth-0 listing of the name first (a PUT would overwrite): none → PUT with
 *   If-None-Match: *; one → onCreateCollision() (adopt it; a conflict name, PUT with
 *   If-None-Match: *; or, for a re-import, a conflict copy; the local checksum is computed off the
 *   main thread when the sizes match). A file without contents and with MayAlreadyExist that the
 *   server has no file for → no error and an Item with an empty id ("not matched"); without
 *   MayAlreadyExist → CannotSynchronize. A missing parent (409/404) → NoSuchItem naming the
 *   parent, and a scan.
 * - modifyItem(): a rename or reparent is a MOVE with Overwrite: F (412 and another item at the
 *   destination → a MOVE to a conflict name of it in the target directory; 404 → NoSuchItem, 409 →
 *   NoSuchItem naming the new parent, both with a scan), done before a content upload.
 *   Contents: when the base contentVersion differs from the stored one, or the PUT with
 *   If-Match: <stored etag> gets 412, the server's current
 *   item is listed: content equal to the local one → adopt it; else FailOnConflict →
 *   VersionConflict; else the local content goes up as conflictFileName() and the reply is the
 *   server's item at that path with shouldFetchContent (another id there: the system merges into
 *   it). PUT 404/409, or a 412 whose listing finds nothing: the parent still there → uploaded as a
 *   new file, replied with its new id (the system merges), the old row tombstoned unless a listing
 *   found it elsewhere meanwhile (then, after the reply, it is announced again: the system merged it
 *   away); a file of another id already at the name with the same content (an earlier attempt's
 *   upload whose reply was lost) is adopted instead of copied; else NoSuchItem naming the parent.
 *   An item a scan tombstoned while its edit was on its way, its folder live: the same edit of a
 *   deleted file, with the item as the edit found it (its folder gone too: at the place the system
 *   has it, when that folder is live). A file the store has tombstoned (moved on the server into a folder nobody
 *   listed looks deleted) with contents to save: the same edit of a deleted file, at its place as the
 *   system has it (new parent and name if changed; its stored folder gone: the system's parent and
 *   name), when that folder is live here; without contents,
 *   or without that folder, NoSuchItem. contentModificationDate without contents is stored in mtime,
 *   no server call; the other fields are accepted and discarded.
 * - deleteItem(): the Space root → NotPermitted. A file whose stored contentVersion differs from
 *   the base → DeletionRejected with the stored item; else DELETE with If-Match: <stored etag>, a
 *   412 lists it: content still the base's → DELETE again with the new etag (once), else
 *   DeletionRejected with the server's item. A directory without Recursive: live stored children,
 *   or children in a depth-1 listing → DirectoryNotEmpty; else DELETE with If-Match: <its etag>.
 *   A recursive one: listed first; another id there → CannotSynchronize; listed at this etag
 *   (children_etag) with every folder below listed → DELETE with If-Match; else (never listed,
 *   changed, maybe only by our own writes inside) → a read-only depth-1 walk
 *   (at most DefaultMaxDeleteWalkFolders folders and DefaultMaxDeleteWalkEntries entries) in which
 *   every entry must have a live row with its id, parent, name, type and, for files, content
 *   version, except in a folder the system never opened (neverOpened(): its entries without a row
 *   go with it, unchecked, within the same limits; a folder MKCOL created counts as opened); then
 *   DELETE with If-Match: <the walked etag>. That the system was given every stored row is checked
 *   before (DomainController's deliver-before-delete check). Anything else, and a 412 on a folder →
 *   DeletionRejected with the stored folder, and a scan. 404 is success when the item's folder is
 *   still at its stored path (listed) and the store has the item there (the folder is then listed
 *   again before its listing is trusted); else that path is stale (a folder above moved on the server,
 *   or the item was renamed or moved) → CannotSynchronize and a scan, nothing tombstoned. Success
 *   tombstones the subtree.
 * - performAction(): actionPinId() sets the items' pin to AlwaysLocal, actionUnpinId() to Inherited (ItemStore::setPin(),
 *   meta_rev and change_seq), signals the working set and, for a pin, asks the host to download each item; an id the store
 *   doesn't have → NoSuchItem naming it and nothing changes; other actions → Unsupported. Needs no server.
 * - A reply of NoSuchItem makes the system drop the item it names (Error::missingId, else as the extension picks it) with
 *   its subtree. When the store still has that item live (e.g. moved on the server since the last scan), it is noted with
 *   its live subtree and a scan requested; after the next complete scan every noted item still live is listed at its place:
 *   there, it is announced again with its subtree (ItemStore::touch(): a new change_seq each) and the working set signalled,
 *   so that the system has it back; not there (gone, or moved where no scan looks), it is tombstoned as the system dropped it.
 *   A DeletionRejected reply announces its item again at once (the system replaces its item with the reply's, which a
 *   change delivered before may have overtaken).
 * - Status mapping beyond TransferManager's: 507 → InsufficientQuota, 403 → NotPermitted.
 */
class SpaceBackend : public SpaceService
{
    Q_OBJECT

public:
    static constexpr int DefaultPageSize = 200;

    SpaceBackend(Account *account, const SpaceRow &space, ItemStore *store, FileProviderHost *host, QObject *parent);
    /// stop()s first: pending completions are answered ServerUnreachable.
    ~SpaceBackend() override;

    // SpaceService
    void start(std::function<void(const Error &error, const Item &rootItem)> completion) override;
    void stop() override;
    void requestScan() override;
    void setHostState(Vfs::HostState state) override;
    QString spaceId() const override;
    /// true: writes are served
    bool writable() const override { return true; }

    // BackendService (the routed calls)
    void itemForIdentifier(const QString &id, ItemCompletion completion) override;
    void enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion) override;
    void fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion completion) override;
    void createItem(const Item &itemTemplate, quint64 fields, int fd, quint64 options, const QString &transferId, WriteCompletion completion) override;
    void modifyItem(const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options, const QString &transferId,
        WriteCompletion completion) override;
    void deleteItem(const QString &id, const ItemVersion &baseVersion, quint64 options, ErrorCompletion completion) override;
    void cancelTransfer(const QString &transferId) override;
    void performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion) override;

    /// The Finder action "Always Keep Downloaded" (OCFPActionPinIdentifier, OCFileProviderKeys.h).
    static QString actionPinId();
    /// Its inverse (OCFPActionUnpinIdentifier).
    static QString actionUnpinId();

    /** The Space-relative paths of the items withheld from listings for a name clash (plan §4.7), sorted.
     *
     * For the client's "not synced" list. A directory's entries are replaced each time it is listed.
     */
    QStringList withheldNames() const;

    /// The delay of the first retry scan after a failed pass, doubling up to max (for tests).
    void setRetryBackoff(std::chrono::milliseconds first, std::chrono::milliseconds max);
    static constexpr std::chrono::milliseconds DefaultFirstRetry = std::chrono::seconds(30);
    static constexpr std::chrono::milliseconds DefaultMaxRetry = std::chrono::seconds(300);
    /// Whether a retry scan is scheduled.
    bool isRetryScheduled() const;

    /// How often a scan pass is a full one (see the class comment), for tests; at least 1 ms.
    void setFullPassInterval(std::chrono::milliseconds interval);
    static constexpr std::chrono::milliseconds DefaultFullPassInterval = std::chrono::hours(6);
    /// The next scan pass is a full one.
    bool isFullPassDue() const { return _fullPassDue; }

    /// Items per enumerateItems page; at least 1.
    void setPageSize(int pageSize);
    int pageSize() const { return _pageSize; }

    /// The bounds of the check before a recursive delete of a changed folder (see deleteItem() above), for tests.
    void setDeleteWalkLimits(int maxFolders, int maxEntries);
    static constexpr int DefaultMaxDeleteWalkFolders = 200;
    static constexpr int DefaultMaxDeleteWalkEntries = 5000;

    /// The transfers of this Space (e.g. for their timeout and concurrency).
    TransferManager *transferManager() const { return _transfers; }

private:
    /// A MKCOL, MOVE or DELETE in flight (spacebackend.cpp).
    class WriteJob;
    /// The state of one createItem or modifyItem (spacebackend.cpp).
    struct Write;
    using WriteRef = std::shared_ptr<Write>;

    /// A request waiting for the network: answered exactly once, by its own path, by stop(), by
    /// leaving Online or by cancelTransfer().
    struct Pending
    {
        /// fetchContents, createItem and modifyItem
        QString transferId;
        /// the listing it waits for, if any
        QPointer<RemoteListingJob> listing;
        /// the MKCOL, MOVE or DELETE it waits for, if any
        QPointer<WriteJob> write;
        std::function<void(const Error &error)> fail;
    };
    using ListingDone = std::function<void(const Error &error, const RemoteItem &self, const QList<RemoteItem> &children)>;

    /// What a MKCOL, MOVE or DELETE replied: its status (also on error), OC-FileId and etag (on success).
    struct WriteReply
    {
        int httpStatus = 0;
        QString fileId;
        QString etag;
    };
    using WriteDone = std::function<void(const Error &error, const WriteReply &reply)>;
    enum class WriteVerb { MkCol, Move, Delete };
    /// What a successful upload reported (TransferManager::UploadResult): what ruling 13's "changed since" check compares.
    struct Uploaded
    {
        /// empty when the server sent none (a TUS upload on oCIS)
        QString etag;
        /// the checksum header of the bytes sent, empty when none was sent
        QByteArray checksum;
    };
    using UploadDone = std::function<void(const Error &error, const QString &fileId, const Uploaded &uploaded)>;

    /// The error a new request gets in the current state; None when it may proceed.
    Error unavailable() const;
    /// unavailable(), and ServerUnreachable while start() has not succeeded.
    Error writeUnavailable() const;
    quint64 addPending(std::function<void(const Error &error)> fail, const QString &transferId = {});
    /// Removes a pending request; false when it was answered already (stop()).
    bool takePending(quint64 requestId);
    /// Ends a pending request with error: its listing or write is dropped without a callback. No-op when answered already.
    void endPending(quint64 requestId, const Error &error);
    /// Ends every pending request with error (stop(), leaving Online).
    void abortPending(const Error &error);
    void list(quint64 requestId, const QString &relPath, PropfindJob::Depth depth, ListingDone done);
    /** Sends a MKCOL, a MOVE (argument: the destination's full URL path) or a DELETE (argument: the
     * If-Match etag, empty for none) for a pending request; done runs only while it is pending.
     */
    void runWrite(quint64 requestId, WriteVerb verb, const QString &relPath, const QString &argument, WriteDone done);

    // writes (see the class comment)
    void addWrite(const WriteRef &write);
    /// Completes a write once: closes its descriptor first. No-op when it was answered already.
    void finishWrite(const WriteRef &write, const Error &error, const Item &item = {}, bool shouldFetchContent = false);
    /** After the reply to a modifyItem under another id (Write::supersededId): the store has id live after all, so it gets a
     * new change_seq and the working set is signalled; the system re-creates the item it merged away.
     */
    void announceAgain(const QString &id);
    /** The path of an edited item; nullopt when the write was completed or handed on: a scan tombstoned the item while its edit
     * was on its way and its folder is live → onEditOfDeleted() with row as the edit found it (that folder gone too: at the
     * parent and name of the request, when that folder is live); else NoSuchItem.
     */
    std::optional<QString> pathOfEdited(const WriteRef &write, const StoredItem &row);
    /// row with the parent and name the store has for it now (a scan may have moved it while a request about it was under way); row when it is gone.
    StoredItem placedNow(const StoredItem &row);
    /// The parent of a write is gone on the server (404/409): NoSuchItem naming it, and a scan to learn where it went.
    void parentGone(const WriteRef &write, const QString &parentId);
    void createDirectory(const WriteRef &write, const QString &parentId, const QString &relPath);
    void createFile(const WriteRef &write, const QString &parentId, const QString &relPath, qint64 templateSize, quint64 options);
    /// A file to create has no contents: "not matched" with MayAlreadyExist, else CannotSynchronize.
    void finishWithoutContents(const WriteRef &write, const QString &relPath, quint64 options);
    void resolveCreateCollision(const WriteRef &write, const QString &parentId, const RemoteItem &server, bool localIsDir, qint64 localSize, quint64 options);
    /** The server has name in parentId (ruling 6a): creates the local item as conflictFileName(name) there (numbered by
     * attempt, lookAtConflictName(); MKCOL, or a PUT with If-None-Match: *; taken → the next attempt) and replies with it. A
     * file of the local content already at a conflict name (an earlier attempt whose reply was lost) is adopted instead.
     */
    void createUnderConflictName(const WriteRef &write, const QString &parentId, const QString &name, bool isDir, quint64 options, int attempt = 0);
    using FreeConflictName = std::function<void(const QString &copyName, const QString &copyPath)>;
    using TakenConflictName = std::function<void(const QString &copyName, const RemoteItem &existing)>;
    /** conflictFileName(name) in parentId, numbered by attempt (0: none), listed first: nothing there → free, an item there →
     * taken decides (adopt it, or the next attempt). Beyond MaxNameTakenRetries + 1 names → CannotSynchronize. The look keeps a
     * server that ignores If-None-Match (oCIS) from overwriting what has the name, and a folder there from blocking it.
     */
    void lookAtConflictName(const WriteRef &write, const QString &parentId, const QString &name, int attempt, FreeConflictName free, TakenConflictName taken);
    /// Whether server is a file with the write's contents: sameContent(), or without a usable server checksum equal size and mtime.
    void hasContentsOf(const WriteRef &write, const RemoteItem &server, std::function<void(bool same)> done);
    /// After a reply under another name (Write::taken): lists taken's path; still there → stored, working set signalled; else a scan.
    void revealTaken(const StoredItem &taken);
    void moveItem(
        const WriteRef &write, const StoredItem &row, const QString &newParentId, const QString &newName, std::function<void(const StoredItem &moved)> next);
    /** The MOVE of row from source: attempt 0 to newName, a 412 there with another item → attempts 1... to the conflict names
     * of newName in newParentId (ruling 6a), each looked at first (lookAtConflictName(); the item itself there already: done);
     * success → the moved row (storeMoved()) to next.
     */
    void sendMove(const WriteRef &write, const StoredItem &row, const QString &source, const QString &newParentId, const QString &newName, int attempt,
        const std::function<void(const StoredItem &moved)> &next);
    /// One MOVE (Overwrite: F) of row from source to targetName in newParentId: 412 → taken; success → the moved row to next.
    void moveTo(const WriteRef &write, const StoredItem &row, const QString &source, const QString &newParentId, const QString &targetName,
        const std::function<void(const StoredItem &moved)> &next, const std::function<void(const QString &targetPath)> &taken);
    /// The item is not at its source: lists targetPath; there → done (storeMoved()), else a scan and CannotSynchronize.
    void findMoved(const WriteRef &write, const StoredItem &row, const QString &newParentId, const QString &newName, const QString &targetPath,
        const std::function<void(const StoredItem &moved)> &next);
    void storeMoved(const WriteRef &write, const RemoteItem &self, const QString &newParentId, const QString &newName,
        const std::function<void(const StoredItem &moved)> &next);
    /// A content PUT with If-Match: <row.etag>; a row without etag is listed first and compared with the base.
    void uploadEdit(const WriteRef &write, const StoredItem &row, bool knownConflict, quint64 options);
    void onEditConflict(const WriteRef &write, const StoredItem &row, quint64 options);
    /** Uploads the write's content as conflictFileName(name) in parentId (lookAtConflictName(); a file of the same content
     * there is an earlier attempt's copy and is taken as it), stores the copy and the server's item at name, signals the
     * working set and replies that item with shouldFetchContent (plan §4.7 row 1). originalId: the modified item, empty for a create.
     */
    void uploadConflictCopy(
        const WriteRef &write, const QString &parentId, const QString &name, const RemoteItem &server, const QString &originalId, int attempt = 0);
    void onEditOfDeleted(const WriteRef &write, const StoredItem &row);
    /** onEditOfDeleted() found server (another id) at row's name: when it has the write's content (sameContent(), or without a
     * usable server checksum equal size and mtime), an earlier attempt of this edit uploaded it: adopt it, no copy; else a conflict copy.
     */
    void adoptOrCopyAfterEditOfDeleted(const WriteRef &write, const StoredItem &row, const RemoteItem &server);
    /** Uploads a dup() of the write's descriptor to relPath in parentId (resumable, TransferManager::upload()); done runs only
     * while the write is pending. createOnly: If-None-Match: *, the upload never overwrites (412 → VersionConflict: the name is taken).
     */
    void upload(const WriteRef &write, const QString &relPath, const QString &parentId, const std::optional<QString> &ifMatchEtag, bool createOnly,
        UploadDone done);
    /// PUTs, MKCOLs and MOVEs that must not overwrite and find the name taken are tried again at most this often (another look, another copy name).
    static constexpr int MaxNameTakenRetries = 4;
    /** Lists relPath (depth 0) after a successful write, stores the server's row under parentId and
     * completes the write with it (ruling 13). The listing failing, or finding another id than
     * expectedId (when set): fallback is stored and replied instead. uploaded: what the upload reported (none for a
     * MKCOL); the reply has shouldFetchContent when changedSinceUpload(). A create whose upload named no item (expectedId
     * empty) and whose listing isn't what was uploaded (sameAsUploaded(), without a usable value: size and mtime) takes the
     * collision path (ruling 6a): the local bytes under a conflict name, the other item revealed. A MKCOL's folder (fallback.isDir) gets
     * fallback.etag, the MKCOL's, as children_etag (none: a mark no etag equals).
     */
    void replyWithServerRow(const WriteRef &write, const QString &parentId, const QString &relPath, const QString &expectedId,
        const std::optional<Uploaded> &uploaded, const StoredItem &fallback);
    /** Whether the server's item is what the upload sent: its etag is the upload's; without an etag, its oc:checksums has the
     * value of the type sent; nullopt when neither can tell.
     */
    static std::optional<bool> sameAsUploaded(const Uploaded &uploaded, const RemoteItem &server);
    /// Not sameAsUploaded(), or that can't be told (safe for an edit: the system fetches).
    static bool changedSinceUpload(const Uploaded &uploaded, const RemoteItem &server);
    /// The checksum header of the write's contents, of the type serverChecksumHeader has (computed on a pool thread); empty when not comparable.
    void checksumOfContents(const WriteRef &write, const QByteArray &serverChecksumHeader, std::function<void(const QByteArray &checksumHeader)> done);
    void sendDelete(quint64 requestId, const StoredItem &row, const QString &ifMatchEtag, const ItemVersion &baseVersion, bool retried);
    /** Lists a file to delete (after a 412, or when the store has no etag for it): still the base's
     * content → DELETE with the listed etag, unless retried; else DeletionRejected with the server's item.
     */
    void recheckDelete(quint64 requestId, const StoredItem &row, const ItemVersion &baseVersion, bool retried);
    struct DeleteWalk;
    /// Lists the next folder of a recursive delete's check; all known as the server has them → DELETE (If-Match), else rejectDelete().
    void walkBeforeDelete(quint64 requestId, const std::shared_ptr<DeleteWalk> &walk);
    /// Every folder below id (stored, live) has had its children listed.
    bool subtreeListed(const QString &id);
    /** A folder whose children the system has never been given: no stored row, or a row never listed (children_etag NULL)
     * that the system doesn't hold (not materialized). A recursive delete takes what is in it as it is (see deleteItem()).
     */
    bool neverOpened(const QString &id);
    /// DeletionRejected with the folder as stored now (NoSuchItem when the store has lost it meanwhile), and a scan.
    void rejectDelete(quint64 requestId, const StoredItem &folder, const QString &reason);
    /** Nothing at the path of an item to delete: gone (onDeleted()) when its folder is still at its stored path with its id
     * and the store has the item where the request had it (that folder is then listed again before its listing is trusted:
     * nothing was deleted, its etag stays, and the item may be back); else the path is stale (a folder above it moved, or a listing found
     * the item renamed or moved meanwhile): CannotSynchronize (and a scan), nothing tombstoned.
     */
    void onDeleteNotFound(quint64 requestId, const StoredItem &row);
    /// The item is gone from the server: tombstones it with its subtree, completes the delete.
    void onDeleted(quint64 requestId, const QString &id);

    /// A row of this Space from a listing entry; name when the entry has none.
    StoredItem rowFrom(const RemoteItem &remote, const QString &parentId, const QString &name) const;
    /** Stores a row the server confirmed, in one transaction. Another live row of its directory with
     * its name is tombstoned with its subtree first (*othersChanged is then true). nullopt on a database
     * error, and when the parent row is no longer live (then a scan is requested: no orphan rows).
     */
    std::optional<StoredItem> storeRow(const StoredItem &row, bool *othersChanged);
    const ExcludedFiles &excludes();

    void servePage(const QString &containerId, const QString &afterId, qint64 startSeq, const EnumerateItemsCompletion &completion);
    void onDownloaded(
        quint64 requestId, const QString &id, const Error &error, const QString &etag, qint64 size, qint64 mtime, const ItemCompletion &completion);
    /// Tombstones id (and its subtree) after the server answered 404; signals the working set if that changed anything.
    void forget(const QString &id);
    void signalWorkingSet();
    /** After a reply with error: notes a live item the system drops for a NoSuchItem (impliedId: the one the extension names
     * when Error::missingId is empty), or announces a DeletionRejected's item again (see the class comment).
     */
    void afterError(const Error &error, const QString &impliedId);
    /** Lists every noted item that is still live at its stored path (a noted item whose noted folder is still its parent goes with
     * that): there → it and its live subtree get a new change_seq and the working set is signalled; not there → forget(); a
     * failed listing keeps it noted.
     */
    void announceDropped();

    void runScan();
    /// The full-pass timer fired: the next pass is a full one.
    void onFullPassDue();
    void onScanFinished(const Error &error, bool changed);
    void setState(Vfs::BackendState state, const QString &message = {});
    void recordWithheld(const QMap<QString, QStringList> &withheld);

    QPointer<Account> _account;
    SpaceRow _space;
    ItemStore *_store;
    QPointer<FileProviderHost> _host;
    TransferManager *_transfers;
    RemoteChangeScanner *_scanner;
    /// the retry scan after a failed pass
    QTimer *_retryTimer;
    std::chrono::milliseconds _firstRetry = DefaultFirstRetry;
    std::chrono::milliseconds _maxRetry = DefaultMaxRetry;
    std::chrono::milliseconds _nextRetry = DefaultFirstRetry;

    Vfs::HostState _hostState = Vfs::HostState::Online;
    Vfs::BackendState _state = Vfs::BackendState::Idle;
    QString _stateMessage;
    bool _started = false;
    bool _stopped = false;
    bool _scanQueued = false;
    int _pageSize = DefaultPageSize;

    std::map<quint64, Pending> _pending;
    quint64 _nextRequestId = 0;
    /// per directory id: the names withheld in its last listing
    QMap<QString, QStringList> _withheld;
    int _maxDeleteWalkFolders = DefaultMaxDeleteWalkFolders;
    int _maxDeleteWalkEntries = DefaultMaxDeleteWalkEntries;
    /// the client's ignore lists, loaded on the first create
    std::unique_ptr<ExcludedFiles> _excludes;
    /// items the system dropped for a NoSuchItem while the store had them live (afterError())
    QSet<QString> _droppedLive;
    /// makes the next pass a full one (setFullPassInterval())
    QTimer *_fullPassTimer;
    bool _fullPassDue = false;
    /// the running pass is a full one
    bool _runningFullPass = false;
};

} // namespace OCC::FileProvider
