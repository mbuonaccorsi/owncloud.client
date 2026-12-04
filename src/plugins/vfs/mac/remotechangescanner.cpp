// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "remotechangescanner.h"

#include "conflictpolicy.h"

#include "account.h"

#include <QHash>
#include <QLoggingCategory>
#include <QSet>

#include <algorithm>
#include <functional>
#include <tuple>

using namespace OCC;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcFpScanner, "plugins.vfs.mac.scanner", QtInfoMsg)

namespace {

StoredItem rowFor(const RemoteItem &remote, const QString &spaceId, const QString &parentId)
{
    StoredItem row;
    row.id = remote.id;
    row.spaceId = spaceId;
    row.parentId = parentId;
    row.name = remote.name;
    row.isDir = remote.isDir;
    row.size = remote.size;
    row.mtime = remote.mtime;
    row.etag = remote.etag;
    row.checksum = remote.checksumHeader;
    row.perms = remote.perms.toString();
    row.shared = remote.shared;
    return row;
}

QString joinPath(const QString &dir, const QString &name)
{
    return dir.isEmpty() ? name : dir + QLatin1Char('/') + name;
}

/// The children of one listing that are stored; the rest is withheld for a name clash.
QList<RemoteItem> acceptedChildren(ItemStore *store, const DirectoryListing &listing, QStringList *withheld)
{
    const auto isStoredChild = [&](const QString &id) {
        const auto row = store->item(id);
        return row && row->parentId == listing.dirId;
    };

    QList<RemoteItem> accepted;
    QHash<QString, qsizetype> byKey;
    for (const auto &child : listing.children) {
        if (child.id == listing.dirId) {
            qCWarning(lcFpScanner) << "Skipping" << child.name << ": it has the id of its own directory" << child.id;
            continue;
        }
        const QString key = clashKey(child.name);
        const auto it = byKey.constFind(key);
        if (it == byKey.cend()) {
            byKey.insert(key, accepted.size());
            accepted.append(child);
            continue;
        }
        RemoteItem &kept = accepted[*it];
        // the one the extension already knows under this name keeps its place
        if (!isStoredChild(kept.id) && isStoredChild(child.id)) {
            qCWarning(lcFpScanner) << "Withholding" << kept.name << ": its name clashes with" << child.name << "in" << listing.dirId;
            withheld->append(kept.name);
            kept = child;
        } else {
            qCWarning(lcFpScanner) << "Withholding" << child.name << ": its name clashes with" << kept.name << "in" << listing.dirId;
            withheld->append(child.name);
        }
    }
    return accepted;
}

}

namespace OCC::FileProvider {

QString clashKey(const QString &name)
{
    return ConflictPolicy::clashKey(name);
}

ApplyResult applyListings(ItemStore *store, const SpaceRow &space, const QList<DirectoryListing> &listings, const ApplyOptions &options)
{
    ApplyResult result;
    const qint64 seqBefore = store->currentSeq();
    // written by someone else since the pass started: newer than guardSeq, but not by this commit
    const auto isNewer = [&](const std::optional<StoredItem> &row) {
        return options.guardSeq >= 0 && row && row->changeSeq > options.guardSeq && row->changeSeq <= seqBefore;
    };
    const auto subtreeHasNewer = [&](const QString &id) {
        QStringList pending{id};
        while (!pending.isEmpty()) {
            const QString current = pending.takeLast();
            if (isNewer(store->item(current))) {
                return true;
            }
            for (const auto &child : store->children(current, {}, -1)) {
                pending.append(child.id);
            }
        }
        return false;
    };

    ItemStore::Transaction transaction(*store);

    // the listings that pass the directory-level guard; one that doesn't holds back the deletions of
    // the pass, as a failed listing does: what moved into its directory is in no applied listing
    bool listingSkipped = false;
    QList<const DirectoryListing *> passing;
    for (const auto &listing : listings) {
        const auto existing = store->item(listing.dirId, /*includeDeleted=*/true);
        const bool live = existing && !existing->deleted;
        if (listing.guarded) {
            const QString childrenEtag = existing ? existing->childrenEtag : QString();
            if (live != listing.listedLive || childrenEtag.isNull() != listing.listedChildrenEtag.isNull() || childrenEtag != listing.listedChildrenEtag) {
                qCInfo(lcFpScanner) << "Skipping the listing of" << listing.dirId << ": the directory changed since it was listed";
                result.skipped = true;
                listingSkipped = true;
                continue;
            }
        }
        if (!live) {
            // its children would land under a tombstone
            qCWarning(lcFpScanner) << "Skipping the listing of" << listing.dirId << ": it has no live row";
            result.skipped = true;
            listingSkipped = true;
            continue;
        }
        passing.append(&listing);
    }
    // where each listed id is listed: a row listed elsewhere moved there, it isn't replaced
    QHash<QString, QString> listedIn;
    for (const auto *listing : std::as_const(passing)) {
        if (listing->withChildren && !listing->makeUnlisted) {
            for (const auto &child : listing->children) {
                listedIn.insert(child.id, listing->dirId);
            }
        }
    }

    // ids listed somewhere in this pass: when they sit below a row being tombstoned they moved, and their upserts move them
    QSet<QString> movedIfBelow(listedIn.keyBegin(), listedIn.keyEnd());
    for (const auto *listing : std::as_const(passing)) {
        movedIfBelow.insert(listing->dirId);
    }
    // tombstones id with its subtree, except for what moved out of it (see movedIfBelow); false on a database error
    std::function<bool(const QString &)> tombstoneLeavingMoved = [&](const QString &id) {
        bool anyMoved = false;
        QStringList pending;
        for (const auto &child : store->children(id, {}, -1)) {
            pending.append(child.id);
        }
        while (!pending.isEmpty() && !anyMoved) {
            const QString current = pending.takeLast();
            anyMoved = movedIfBelow.contains(current);
            for (const auto &child : store->children(current, {}, -1)) {
                pending.append(child.id);
            }
        }
        if (!anyMoved) {
            return store->tombstoneSubtree(id) >= 0;
        }
        if (store->tombstone(id) < 0) {
            return false;
        }
        for (const auto &child : store->children(id, {}, -1)) {
            if (movedIfBelow.contains(child.id)) {
                qCInfo(lcFpScanner) << "Keeping" << child.id << child.name << ": it moved out of" << id;
                continue;
            }
            if (!tombstoneLeavingMoved(child.id)) {
                return false;
            }
        }
        return true;
    };
    // listed directories whose children_etag stays: a listed child directory has changes nobody walked yet
    QSet<QString> holdChildrenEtag;

    QSet<QString> seen;
    QList<std::pair<const DirectoryListing *, QSet<QString>>> applied;
    for (const auto *listing : std::as_const(passing)) {
        seen.insert(listing->dirId);
        if (listing->makeUnlisted) {
            continue;
        }

        // the self entry, built from the existing row: the name and parent stay the store's (a listing is by path)
        const auto existing = store->item(listing->dirId);
        if (!existing) {
            // tombstoned by an earlier listing of this commit
            result.skipped = true;
            listingSkipped = true;
            continue;
        }
        if (isNewer(existing)) {
            result.skipped = true;
        } else {
            StoredItem row = *existing;
            row.etag = listing->self.etag;
            row.perms = listing->self.perms.toString();
            if (listing->dirId != space.rootItemId) {
                // the Space root gets etag and perms only (ruling 12), any other directory the server columns
                row.isDir = listing->self.isDir;
                row.size = listing->self.size;
                row.mtime = listing->self.mtime;
                row.checksum = listing->self.checksumHeader;
                row.shared = listing->self.shared;
            }
            if (store->upsert(row) < 0) {
                return result;
            }
        }

        if (!listing->withChildren) {
            continue;
        }
        QStringList withheld;
        const auto children = acceptedChildren(store, *listing, &withheld);
        QSet<QString> accepted;
        for (const auto &child : children) {
            accepted.insert(child.id);
        }
        // the live rows of this directory by clash key, for same-name replacement
        QHash<QString, QList<StoredItem>> storedByKey;
        for (const auto &stored : store->children(listing->dirId, {}, -1)) {
            storedByKey[clashKey(stored.name)].append(stored);
        }

        for (const auto &child : children) {
            if (child.id == space.rootItemId) {
                qCWarning(lcFpScanner) << "Skipping" << child.name << ": it has the id of the Space root";
                continue;
            }
            seen.insert(child.id);
            const auto storedChild = store->item(child.id, /*includeDeleted=*/true);
            if (options.guardSeq >= 0 && isNewer(storedChild)) {
                qCInfo(lcFpScanner) << "Not overwriting" << child.id << child.name << ": it changed since it was listed";
                result.skipped = true;
                continue;
            }
            if (options.holdForChangedListedChildren && child.isDir && storedChild && !storedChild->deleted && storedChild->isDir
                && !storedChild->childrenEtag.isNull() && storedChild->childrenEtag != child.etag) {
                // the scan reaches that child only through this directory: it must still look changed
                holdChildrenEtag.insert(listing->dirId);
            }
            // a new item took the name of one that is gone: the old row goes now, also while
            // other tombstones are held back, so that no two live rows share a name
            bool blocked = false;
            for (const auto &old : storedByKey.value(clashKey(child.name))) {
                if (old.id == child.id) {
                    continue;
                }
                if (accepted.contains(old.id) || listedIn.contains(old.id)) {
                    // listed under another name: its own upsert renames it, unless it changed since it was listed and keeps the
                    // name (see "Not overwriting"): then this one waits for the next pass, or two live rows would share the name
                    if (options.guardSeq >= 0 && isNewer(store->item(old.id))) {
                        qCInfo(lcFpScanner) << "Not storing" << child.id << child.name << ":" << old.id << "has the name and changed since it was listed";
                        blocked = true;
                        break;
                    }
                    continue;
                }
                if (options.guardSeq >= 0 && subtreeHasNewer(old.id)) {
                    // the old one was confirmed after this listing was taken: decide in the next pass
                    qCInfo(lcFpScanner) << "Not replacing" << old.id << old.name << "with" << child.id << ": it changed since it was listed";
                    blocked = true;
                    break;
                }
                qCInfo(lcFpScanner) << "Replaced on the server:" << old.id << old.name << "by" << child.id;
                if (!tombstoneLeavingMoved(old.id)) {
                    return result;
                }
            }
            if (blocked) {
                result.skipped = true;
                continue;
            }
            if (store->upsert(rowFor(child, space.spaceId, listing->dirId)) < 0) {
                return result;
            }
        }
        result.withheld.insert(listing->dirId, withheld);
        applied.append({listing, accepted});
    }

    // after all upserts: an id that reappeared in another listed directory moved
    for (const auto &entry : std::as_const(applied)) {
        const DirectoryListing *listing = entry.first;
        const QSet<QString> &accepted = entry.second;
        // the invariant, whatever happened above: never two live rows with clashing names in one directory
        QHash<QString, QList<StoredItem>> byKey;
        for (const auto &stored : store->children(listing->dirId, {}, -1)) {
            byKey[clashKey(stored.name)].append(stored);
        }
        for (const auto &group : std::as_const(byKey)) {
            const bool clashesWithListed = std::any_of(group.cbegin(), group.cend(), [&](const StoredItem &row) { return accepted.contains(row.id); });
            if (group.size() < 2 || !clashesWithListed) {
                continue;
            }
            for (const auto &row : group) {
                if (!accepted.contains(row.id)) {
                    qCWarning(lcFpScanner) << "Removing" << row.id << row.name << ": its name clashes with a listed item";
                    if (store->tombstoneSubtree(row.id) < 0) {
                        return result;
                    }
                }
            }
        }

        if (!options.tombstoneMissing || listingSkipped) {
            continue;
        }
        for (const auto &stored : store->children(listing->dirId, {}, -1)) {
            if (seen.contains(stored.id)) {
                continue;
            }
            if (options.guardSeq >= 0 && subtreeHasNewer(stored.id)) {
                qCInfo(lcFpScanner) << "Not deleting" << stored.id << stored.name << ": its subtree changed since it was listed";
                result.skipped = true;
                continue;
            }
            qCInfo(lcFpScanner) << "Gone from the server:" << stored.id << stored.name;
            if (store->tombstoneSubtree(stored.id) < 0) {
                return result;
            }
        }
    }

    // a directory that may not be listed (403): unlisted, its descendants gone from the store
    for (const auto *listing : std::as_const(passing)) {
        if (!listing->makeUnlisted) {
            continue;
        }
        const auto children = store->children(listing->dirId, {}, -1);
        if (options.guardSeq >= 0 && std::any_of(children.cbegin(), children.cend(), [&](const StoredItem &child) { return subtreeHasNewer(child.id); })) {
            // written meanwhile: unlisting now would leave that row live below an unlisted directory,
            // which no pass visits; it stays listed, and the follow-up pass tries again
            qCInfo(lcFpScanner) << "Not making" << listing->dirId << "unlisted yet: a row below it changed since the pass started";
            result.skipped = true;
            continue;
        }
        qCInfo(lcFpScanner) << "Making" << listing->dirId << "unlisted";
        if (!store->setChildrenEtag(listing->dirId, QString())) {
            return result;
        }
        for (const auto &stored : children) {
            if (store->tombstoneSubtree(stored.id) < 0) {
                return result;
            }
        }
    }

    // only a complete view of a directory marks it listed
    if (options.recordChildrenEtags && !result.skipped) {
        for (const auto &entry : std::as_const(applied)) {
            const DirectoryListing *listing = entry.first;
            if (listing->withChildren && !options.keepChildrenEtag.contains(listing->dirId) && !holdChildrenEtag.contains(listing->dirId)) {
                // false for a vanished row; a database error fails the transaction
                std::ignore = store->setChildrenEtag(listing->dirId, listing->self.etag);
            }
        }
    }
    if (!options.lastRootEtag.isNull() && !result.skipped) {
        auto row = store->space(space.spaceId);
        if (!row) {
            qCWarning(lcFpScanner) << "No row for Space" << space.spaceId;
            return result;
        }
        row->lastRootEtag = options.lastRootEtag;
        if (!store->upsertSpace(*row)) {
            return result;
        }
    }

    if (!transaction.commit()) {
        qCWarning(lcFpScanner) << "Could not apply the listings of Space" << space.spaceId;
        return result;
    }
    result.ok = true;
    result.changed = store->currentSeq() != seqBefore;
    result.childrenEtagHeld = !holdChildrenEtag.isEmpty();
    return result;
}

RemoteChangeScanner::RemoteChangeScanner(Account *account, const QString &spaceId, ItemStore *store, QObject *parent)
    : QObject(parent)
    , _account(account)
    , _spaceId(spaceId)
    , _store(store)
{
}

RemoteChangeScanner::~RemoteChangeScanner()
{
    abort();
}

void RemoteChangeScanner::start(bool full)
{
    Q_ASSERT(!_running);
    _running = true;
    _full = full;
    ++_pass;
    _queue.clear();
    _listings.clear();
    _failures.clear();
    _parentOf.clear();
    _withheld.clear();
    _followUpNeeded = false;
    _guardSeq = _store->currentSeq();

    const auto space = _store->space(_spaceId);
    if (!space || space->rootItemId.isEmpty()) {
        // keep finished() out of start()
        QMetaObject::invokeMethod(
            this,
            [this, pass = _pass] {
                if (_running && _pass == pass) {
                    finish({ErrorCode::CannotSynchronize, tr("The Space %1 is not set up").arg(_spaceId), {}}, false);
                }
            },
            Qt::QueuedConnection);
        return;
    }
    _space = *space;
    qCDebug(lcFpScanner) << "Scanning Space" << _spaceId << (_full ? "(full)" : "");
    list(QString(), _space.rootItemId, QString());
}

void RemoteChangeScanner::abort()
{
    if (!_running) {
        return;
    }
    qCInfo(lcFpScanner) << "Aborting the scan of Space" << _spaceId;
    _running = false;
    ++_pass;
    if (_job) {
        // emits finished() to nobody, then deletes itself
        _job->disconnect(this);
        _job->abort();
        _job.clear();
    }
    _queue.clear();
    _listings.clear();
    _failures.clear();
    _parentOf.clear();
}

void RemoteChangeScanner::list(const QString &relPath, const QString &dirId, const QString &parentDirId)
{
    _parentOf.insert(dirId, parentDirId);

    // the directory as it is now, for the commit-time staleness guard
    DirectoryListing listed;
    listed.dirId = dirId;
    listed.guarded = true;
    if (const auto row = _store->item(dirId)) {
        listed.listedLive = true;
        listed.listedChildrenEtag = row->childrenEtag;
    }

    auto job = new RemoteListingJob(_account, _space.davUrl, relPath, PropfindJob::Depth::One, this);
    _job = job;
    connect(
        job, &RemoteListingJob::finished, this, [this, relPath, listed](const Error &error, const RemoteItem &self, const QList<RemoteItem> &children) mutable {
            _job.clear();
            listed.self = self;
            listed.children = children;
            onListed(relPath, listed, error);
        });
    job->start();
}

void RemoteChangeScanner::onListed(const QString &relPath, const DirectoryListing &listed, const Error &error)
{
    const QString &dirId = listed.dirId;
    const bool isRoot = dirId == _space.rootItemId;
    Error failure = error;
    if (!failure && listed.self.id != dirId) {
        // the path now names another item: the store's view is out of date, a later pass retries
        failure = {ErrorCode::CannotSynchronize, tr("The folder %1 changed on the server during the scan").arg(relPath), {}};
    }
    if (failure) {
        qCInfo(lcFpScanner) << "Scan of Space" << _spaceId << "failed listing" << relPath << ":" << failure.message;
        if (isRoot) {
            // nothing to walk, nothing to apply
            finish(failure, false);
        } else {
            onDirectoryFailed(listed, failure);
        }
        return;
    }
    _notFoundPasses.remove(dirId);

    DirectoryListing listing = listed;
    if (isRoot) {
        if (!_full && !_space.lastRootEtag.isEmpty() && listing.self.etag == _space.lastRootEtag) {
            qCDebug(lcFpScanner) << "Space" << _spaceId << "unchanged";
            finish({}, false);
            return;
        }
        Q_EMIT walking();
        if (!_running) {
            return;
        }
        // an unlisted root (never enumerated) only gets its new etag, like any unlisted directory
        listing.withChildren = listing.listedLive && !listing.listedChildrenEtag.isNull();
    }
    _listings.append(listing);

    if (listing.withChildren) {
        for (const auto &child : std::as_const(listing.children)) {
            if (!child.isDir) {
                continue;
            }
            const auto stored = _store->item(child.id);
            // only directories somebody has listed, and only when they changed since (a full pass: changed or not)
            if (stored && stored->isDir && !stored->childrenEtag.isNull() && (_full || stored->childrenEtag != child.etag)) {
                _queue.append({joinPath(relPath, child.name), child.id, dirId});
            }
        }
    }
    listNext();
}

void RemoteChangeScanner::onDirectoryFailed(const DirectoryListing &listed, const Error &error)
{
    bool unlist = error.code == ErrorCode::NotPermitted;
    if (error.code == ErrorCode::NoSuchItem) {
        // its parent listed it a moment ago: transient, unless it persists
        unlist = ++_notFoundPasses[listed.dirId] >= FailedPassesBeforeTombstones;
    }
    if (unlist) {
        // not a failure: the directory becomes unlisted, and the pass can still complete
        _notFoundPasses.remove(listed.dirId);
        DirectoryListing unlisted;
        unlisted.dirId = listed.dirId;
        unlisted.guarded = listed.guarded;
        unlisted.listedLive = listed.listedLive;
        unlisted.listedChildrenEtag = listed.listedChildrenEtag;
        unlisted.makeUnlisted = true;
        _listings.append(unlisted);
        listNext();
        return;
    }
    // treated like an unlisted directory for this pass; the walk goes on past its subtree
    _failures.append({listed.dirId, error});
    if (error.code == ErrorCode::NotAuthenticated) {
        // every further listing would fail the same way
        commit();
        return;
    }
    listNext();
}

void RemoteChangeScanner::listNext()
{
    if (_queue.isEmpty()) {
        commit();
        return;
    }
    const auto next = _queue.takeFirst();
    list(next.relPath, next.dirId, next.parentDirId);
}

void RemoteChangeScanner::commit()
{
    // the walk ended early (NotAuthenticated): what is still queued wasn't listed, which is a
    // failure too, so that it and the path to it stay unlisted-looking and a later pass reaches it
    for (const auto &queued : std::as_const(_queue)) {
        _parentOf.insert(queued.dirId, queued.parentDirId);
        _failures.append({queued.dirId, _failures.isEmpty() ? Error{ErrorCode::Cancelled, tr("The scan ended early"), {}} : _failures.constLast().second});
    }
    _queue.clear();

    const bool failed = !_failures.isEmpty();
    if (failed) {
        ++_failedPasses;
    }
    // held back after a failure, so that a short outage costs no re-download; not for ever
    const bool tombstones = !failed || _failedPasses >= FailedPassesBeforeTombstones;

    ApplyOptions options;
    options.guardSeq = _guardSeq;
    // this pass walks those children itself
    options.holdForChangedListedChildren = false;
    options.tombstoneMissing = tombstones;
    options.recordChildrenEtags = tombstones;
    for (const auto &[dirId, error] : std::as_const(_failures)) {
        // the failed directory and the path to it stay unlisted-looking, so that the next pass reaches it
        for (QString id = dirId; !id.isEmpty(); id = _parentOf.value(id)) {
            options.keepChildrenEtag.insert(id);
        }
    }
    if (!failed) {
        options.lastRootEtag = _listings.constFirst().self.etag;
    }
    const auto result = applyListings(_store, _space, _listings, options);
    if (!result.ok) {
        finish({ErrorCode::CannotSynchronize, tr("Could not store the changes of the Space %1").arg(_spaceId), {}}, false);
        return;
    }
    _withheld = result.withheld;
    _followUpNeeded = result.skipped;
    if (!failed && !result.skipped) {
        _failedPasses = 0;
        _notFoundPasses.clear();
    }
    qCInfo(lcFpScanner) << "Scan of Space" << _spaceId
                        << (failed                  ? "incomplete,"
                                   : result.skipped ? "applied in part, changed meanwhile:"
                                                    : "complete:")
                        << _listings.size() << "listings," << _failures.size() << "failed," << (result.changed ? "changes" : "no changes")
                        << (tombstones ? "" : "(deletions held back)");
    finish(failed ? _failures.constFirst().second : Error{}, result.changed);
}

void RemoteChangeScanner::finish(const Error &error, bool changed)
{
    _running = false;
    _queue.clear();
    _listings.clear();
    _failures.clear();
    _parentOf.clear();
    Q_EMIT finished(error, changed);
}

} // namespace OCC::FileProvider
