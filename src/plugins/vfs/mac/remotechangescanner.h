// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fptypes.h"
#include "itemstore.h"
#include "remotelisting.h"

#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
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
};

/// How applyListings() writes.
struct ApplyOptions
{
    /** A complete pass: children missing from the listings are tombstoned and children_etag is recorded.
     *
     * false after a failed listing: upserts only, so that nothing is deleted on the strength of a
     * partial view, and no children_etag, so that the next pass lists them again.
     */
    bool complete = true;
    /** The row-level staleness guard: when >= 0, a row whose change_seq is above it (written by
     * someone else since, e.g. enumerateItems or fetchContents) is neither upserted nor tombstoned.
     */
    qint64 guardSeq = -1;
    /// When not null, written to the Space's last_root_etag in the same transaction (complete and nothing skipped only).
    QString lastRootEtag;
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
    /// per applied directory id (withChildren only): the names withheld for a name clash, possibly empty
    QMap<QString, QStringList> withheld;
};

/** The key under which two names clash on the local file system: NFC, case-folded.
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
 * Rows newer than ApplyOptions::guardSeq are not written.
 *
 * Then, for a complete pass only, after all upserts (so that an id that moved to another
 * listed directory is an update, not a delete): every live stored child of an applied
 * directory that was in none of the listings is tombstoned with its subtree, unless a row
 * of that subtree is newer than guardSeq. Withheld items count as not listed. Finally, when
 * nothing was skipped, each applied directory's children_etag becomes its self etag and
 * lastRootEtag is written.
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
 * A failed listing ends the walk: the upserts of the listings that succeeded are applied,
 * nothing is tombstoned, and neither children_etag nor last_root_etag is written, so that
 * the next pass walks again; finished() reports the listing's error.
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
    RemoteChangeScanner(Account *account, const QString &spaceId, ItemStore *store, QObject *parent = nullptr);
    ~RemoteChangeScanner() override;

    /// Starts a pass; finished() follows, never synchronously. Not while isRunning().
    void start();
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
    void list(const QString &relPath, const QString &dirId);
    void onListed(const QString &relPath, const DirectoryListing &listed, const Error &error);
    void listNext();
    /// Applies what was listed and emits finished(); error None for a complete pass.
    void commit(const Error &error);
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
    QPointer<RemoteListingJob> _job;
    /// (relPath, dirId) still to list
    QList<std::pair<QString, QString>> _queue;
    QList<DirectoryListing> _listings;
    QMap<QString, QStringList> _withheld;
};

} // namespace OCC::FileProvider
