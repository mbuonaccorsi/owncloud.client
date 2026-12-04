// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fptypes.h"
#include "itemstore.h"
#include "remotelisting.h"

#include <QHash>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>

namespace OCC {
class Account;
}

namespace OCC::FileProvider {

/// One PROPFIND of a directory of a Space, to be applied to the store with applyListings().
struct DirectoryListing
{
    /// The stored id of the listed directory (SpaceRow::rootItemId for the Space root); self.id must equal it.
    QString dirId;
    RemoteItem self;
    QList<RemoteItem> children;
    /** Whether the children are applied.
     *
     * false for a directory nobody has listed yet (children_etag NULL, e.g. a Space root
     * before its first enumeration): only its own row is updated, as for any unlisted directory.
     */
    bool withChildren = true;
    /** The directory-level staleness guard: when set, the listing is skipped at commit if the
     * directory's children_etag or its live/deleted state differ from these, recorded when the
     * listing was requested.
     */
    bool guarded = false;
    QString listedChildrenEtag;
    bool listedLive = false;
    /** The directory may not be listed (403, or a 404 that persisted): instead of applying children,
     * it becomes unlisted. Its children_etag is cleared and its descendants are tombstoned (not
     * the directory itself); self and children are unused.
     */
    bool makeUnlisted = false;
};

/// How applyListings() writes.
struct ApplyOptions
{
    /** Tombstone the live children of each applied directory that are in none of the listings.
     *
     * false while deletions are held back after failed listings: an item moved into a directory
     * whose listing failed would look deleted. Same-name replacements are applied anyway.
     */
    bool tombstoneMissing = true;
    /// Record each applied directory's children_etag (its self etag), unless something was skipped.
    bool recordChildrenEtags = true;
    /// Directories whose children_etag is not recorded: a failed directory and the path to it, so that the next pass reaches it.
    QSet<QString> keepChildrenEtag;
    /** The row-level staleness guard: when >= 0, a row whose change_seq is above it (written by
     * someone else since, e.g. enumerateItems or fetchContents) is neither upserted nor tombstoned.
     */
    qint64 guardSeq = -1;
    /// When not null, written to the Space's last_root_etag in the same transaction (only if nothing was skipped).
    QString lastRootEtag;
    /** Keep a directory's old children_etag when one of its listed child directories (children_etag
     * not NULL) came back with an etag other than that children_etag: a scan reaches the child only
     * through the directory, which must still look changed (ApplyResult::childrenEtagHeld).
     * For a single listing (enumerateItems); the scanner walks such children in the same pass.
     */
    bool holdForChangedListedChildren = true;
};

/// What applyListings() did.
struct ApplyResult
{
    /// false on a database error: nothing was written
    bool ok = false;
    /// at least one change_seq was taken
    bool changed = false;
    /** A staleness guard skipped a listing or a row: what was applied is not the whole view.
     *
     * No children_etag and no last_root_etag were written; another pass is needed.
     */
    bool skipped = false;
    /// holdForChangedListedChildren kept a directory's children_etag: a scan should walk below it.
    bool childrenEtagHeld = false;
    /// per applied directory id (withChildren only): the names withheld for a name clash, possibly empty
    QMap<QString, QStringList> withheld;
};

/** The key under which two names clash on the local file system: NFC, case-folded (ConflictPolicy::clashKey()).
 *
 * The server is case-sensitive and keeps Unicode normalisation; APFS usually is neither.
 */
QString clashKey(const QString &name);

/** Applies directory listings of one Space to the store, in one ItemStore::Transaction (plan §2.3 scanner step 3).
 *
 * A guarded listing whose directory changed since it was requested (children_etag or
 * live/deleted state, DirectoryListing::guarded) is skipped whole; so is a listing of a
 * directory that is not live now (its children would land under a tombstone).
 *
 * For each other listing, in order:
 * - the self entry: the Space root's row (dirId == space.rootItemId) gets etag and perms only,
 *   built from the existing row (name and parentId stay folderName and rootContainerId(), ruling 12);
 *   another directory's row gets the server columns but keeps its stored name and parentId;
 * - with children: every child becomes a row under dirId. Of two children whose names clash
 *   (clashKey()), the one already stored under dirId stays, else the first in the server's
 *   order; the other is withheld: not stored, logged and reported in ApplyResult::withheld.
 *   A child that takes the name (clashKey()) of a live row the listings no longer contain
 *   replaces it: the old row is tombstoned with its subtree at once, also while
 *   tombstoneMissing is off, so that no two live rows of a directory share a name. What is
 *   listed elsewhere in the listings is left out of that subtree: it moved, and its upsert moves it.
 * Rows newer than ApplyOptions::guardSeq are not written (and a child is not stored when the
 * row it would replace is newer).
 *
 * Then, after all upserts (so that an id that moved to another listed directory is an update,
 * not a delete): any remaining live row whose name clashes with a listed child is tombstoned
 * (the invariant); with tombstoneMissing, every live stored child of an applied directory that
 * was in none of the listings is tombstoned with its subtree, unless a row of that subtree is
 * newer than guardSeq. Withheld items count as not listed. A listing skipped by the guard holds
 * these deletions back, as a failed listing does (what moved into its directory is in no
 * applied listing). makeUnlisted directories are made unlisted, unless a row below one is newer
 * than guardSeq (then it stays listed and the commit counts as skipped). Finally, when nothing was skipped, each applied directory's children_etag becomes
 * its self etag (recordChildrenEtags, except keepChildrenEtag) and lastRootEtag is written.
 */
ApplyResult applyListings(ItemStore *store, const SpaceRow &space, const QList<DirectoryListing> &listings, const ApplyOptions &options);

/** One pass of remote change detection for a Space (plan §2.3 steps 1-4, §4.3).
 *
 * A pass lists the Space root (depth 1). When the root's self etag equals the Space's
 * last_root_etag the pass ends there, writing nothing: one PROPFIND. Otherwise it walks,
 * one listing at a time, into the directories that are listed (children_etag not NULL)
 * and whose etag differs from their children_etag, and applies everything with
 * applyListings() in one transaction; last_root_etag is written with it.
 *
 * Compare with children_etag rather than the stored etag: a directory whose listing
 * failed keeps its old children_etag, so a later pass lists it again.
 *
 * A directory whose listing failed is treated like an unlisted directory for that pass: the
 * walk goes on past its subtree, and the pass is incomplete (no last_root_etag, no
 * children_etag for it or the path to it); finished() reports the first failure. The
 * scanner counts consecutive passes with a failure: below FailedPassesBeforeTombstones only
 * upserts are applied (an item moved into the failed directory would look deleted, and a
 * short outage should cost no re-download) and no children_etag is recorded; from then on
 * deletions are applied as in a complete pass, with the failed directories as not listed,
 * and the directories that listed get their children_etag. A complete pass resets the count.
 * - 403 on a directory is not a failure: the directory becomes unlisted (makeUnlisted).
 * - 404 on a directory its parent just listed is a failure; the third consecutive pass with
 *   it makes the directory unlisted like a 403.
 * - 5xx and timeouts are failures, never make a directory unlisted.
 * - NotAuthenticated ends the walk (every further listing would fail too); the directories
 *   still queued count as failed.
 * A failed root listing ends the pass with nothing applied and doesn't count.
 *
 * Staleness: the listings are applied at the end of the walk, so the commit guards against
 * writes made meanwhile by enumerateItems or fetchContents. Each listing records its
 * directory's children_etag and live state when requested, and the pass records the store's
 * seq when it starts (ApplyOptions::guardSeq). Whatever the guards skip makes the pass
 * incomplete: no children_etag, no last_root_etag, and followUpNeeded() asks for another pass.
 *
 * Main thread only. Signalling the extension is the caller's (SpaceBackend).
 */
class RemoteChangeScanner : public QObject
{
    Q_OBJECT
public:
    /// Consecutive passes with a failed listing before deletions are applied anyway.
    static constexpr int FailedPassesBeforeTombstones = 3;

    RemoteChangeScanner(Account *account, const QString &spaceId, ItemStore *store, QObject *parent = nullptr);
    ~RemoteChangeScanner() override;

    /** Starts a pass; finished() follows, never synchronously. Not while isRunning().
     *
     * full: the etags are not trusted (a server whose etags didn't propagate, plan risk 6): the root's etag equal to
     * last_root_etag doesn't end the pass, and every listed directory is walked, changed or not. Unlisted directories
     * stay unlisted, as in every pass.
     */
    void start(bool full = false);
    /// Ends a running pass: nothing more is written and nothing is emitted. No-op when idle.
    void abort();
    bool isRunning() const { return _running; }

    /// The withheld names of the directories the last pass applied, per directory id (see ApplyResult); empty while running.
    QMap<QString, QStringList> lastWithheld() const { return _withheld; }

    /// The last pass's commit skipped listings or rows that changed while it walked: run another pass.
    bool followUpNeeded() const { return _followUpNeeded; }

Q_SIGNALS:
    /// The root's etag differs from last_root_etag: this pass walks and writes.
    void walking();
    /// The pass ended: error None on success; changed: a change_seq was taken.
    void finished(const OCC::FileProvider::Error &error, bool changed);

private:
    struct QueuedDirectory
    {
        QString relPath;
        QString dirId;
        QString parentDirId;
    };

    void list(const QString &relPath, const QString &dirId, const QString &parentDirId);
    void onListed(const QString &relPath, const DirectoryListing &listed, const Error &error);
    void onDirectoryFailed(const DirectoryListing &listed, const Error &error);
    void listNext();
    /// Applies what was listed and emits finished().
    void commit();
    void finish(const Error &error, bool changed);

    QPointer<Account> _account;
    const QString _spaceId;
    ItemStore *_store;

    bool _running = false;
    /// counts passes, so that a queued failure of an aborted pass is dropped
    quint64 _pass = 0;
    SpaceRow _space;
    /// the store's seq when the pass started (ApplyOptions::guardSeq)
    qint64 _guardSeq = -1;
    bool _followUpNeeded = false;
    /// the running pass ignores the etags (start())
    bool _full = false;
    QPointer<RemoteListingJob> _job;
    QList<QueuedDirectory> _queue;
    QList<DirectoryListing> _listings;
    /// the directories whose listing failed in this pass
    QList<std::pair<QString, Error>> _failures;
    /// walked directory id -> the directory whose listing queued it
    QHash<QString, QString> _parentOf;
    /// consecutive passes with a failed listing (in memory)
    int _failedPasses = 0;
    /// per directory: consecutive passes with a 404 on its listing
    QHash<QString, int> _notFoundPasses;
    QMap<QString, QStringList> _withheld;
};

} // namespace OCC::FileProvider
