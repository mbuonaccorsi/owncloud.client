// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "remotechangescanner.h"

#include "account.h"

#include <QHash>
#include <QLoggingCategory>
#include <QSet>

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
    return name.normalized(QString::NormalizationForm_C).toCaseFolded();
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
    QSet<QString> seen;
    QList<const DirectoryListing *> applied;

    for (const auto &listing : listings) {
        const auto existing = store->item(listing.dirId, /*includeDeleted=*/true);
        const bool live = existing && !existing->deleted;
        if (listing.guarded) {
            const QString childrenEtag = existing ? existing->childrenEtag : QString();
            if (live != listing.listedLive || childrenEtag.isNull() != listing.listedChildrenEtag.isNull() || childrenEtag != listing.listedChildrenEtag) {
                qCInfo(lcFpScanner) << "Skipping the listing of" << listing.dirId << ": the directory changed since it was listed";
                result.skipped = true;
                continue;
            }
        }
        if (!live) {
            // its children would land under a tombstone
            qCWarning(lcFpScanner) << "Skipping the listing of" << listing.dirId << ": it has no live row";
            result.skipped = true;
            continue;
        }
        seen.insert(listing.dirId);
        applied.append(&listing);

        // the self entry, built from the existing row: the name and parent stay the store's (a listing is by path)
        if (isNewer(existing)) {
            result.skipped = true;
        } else {
            StoredItem row = *existing;
            row.etag = listing.self.etag;
            row.perms = listing.self.perms.toString();
            if (listing.dirId != space.rootItemId) {
                // the Space root gets etag and perms only (ruling 12), any other directory the server columns
                row.isDir = listing.self.isDir;
                row.size = listing.self.size;
                row.mtime = listing.self.mtime;
                row.checksum = listing.self.checksumHeader;
                row.shared = listing.self.shared;
            }
            if (store->upsert(row) < 0) {
                return result;
            }
        }

        if (!listing.withChildren) {
            continue;
        }
        QStringList withheld;
        const auto children = acceptedChildren(store, listing, &withheld);
        for (const auto &child : children) {
            if (child.id == space.rootItemId) {
                qCWarning(lcFpScanner) << "Skipping" << child.name << ": it has the id of the Space root";
                continue;
            }
            seen.insert(child.id);
            if (options.guardSeq >= 0 && isNewer(store->item(child.id, /*includeDeleted=*/true))) {
                qCInfo(lcFpScanner) << "Not overwriting" << child.id << child.name << ": it changed since it was listed";
                result.skipped = true;
                continue;
            }
            if (store->upsert(rowFor(child, space.spaceId, listing.dirId)) < 0) {
                return result;
            }
        }
        result.withheld.insert(listing.dirId, withheld);
    }

    if (options.complete) {
        // after all upserts: an id that reappeared in another listed directory moved
        for (const auto *listing : std::as_const(applied)) {
            if (!listing->withChildren) {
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
    }

    // only a complete view of every applied directory marks them listed
    if (options.complete && !result.skipped) {
        for (const auto *listing : std::as_const(applied)) {
            if (listing->withChildren) {
                // false for a vanished row; a database error fails the transaction
                std::ignore = store->setChildrenEtag(listing->dirId, listing->self.etag);
            }
        }
        if (!options.lastRootEtag.isNull()) {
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
    }

    if (!transaction.commit()) {
        qCWarning(lcFpScanner) << "Could not apply the listings of Space" << space.spaceId;
        return result;
    }
    result.ok = true;
    result.changed = store->currentSeq() != seqBefore;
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

void RemoteChangeScanner::start()
{
    Q_ASSERT(!_running);
    _running = true;
    ++_pass;
    _queue.clear();
    _listings.clear();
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
    qCDebug(lcFpScanner) << "Scanning Space" << _spaceId;
    list(QString(), _space.rootItemId);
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
}

void RemoteChangeScanner::list(const QString &relPath, const QString &dirId)
{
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
    if (error) {
        qCInfo(lcFpScanner) << "Scan of Space" << _spaceId << "failed listing" << relPath << ":" << error.message;
        commit(error);
        return;
    }
    const QString &dirId = listed.dirId;
    if (listed.self.id != dirId) {
        // the path now names another item: the store's view is out of date, the next pass retries
        commit({ErrorCode::CannotSynchronize, tr("The folder %1 changed on the server during the scan").arg(relPath), {}});
        return;
    }

    DirectoryListing listing = listed;
    if (dirId == _space.rootItemId) {
        if (!_space.lastRootEtag.isEmpty() && listing.self.etag == _space.lastRootEtag) {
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
            // only directories somebody has listed, and only when they changed since
            if (stored && stored->isDir && !stored->childrenEtag.isNull() && stored->childrenEtag != child.etag) {
                _queue.append({joinPath(relPath, child.name), child.id});
            }
        }
    }
    listNext();
}

void RemoteChangeScanner::listNext()
{
    if (_queue.isEmpty()) {
        commit({});
        return;
    }
    const auto [relPath, dirId] = _queue.takeFirst();
    list(relPath, dirId);
}

void RemoteChangeScanner::commit(const Error &error)
{
    if (_listings.isEmpty()) {
        finish(error, false);
        return;
    }
    ApplyOptions options;
    options.complete = !error;
    options.guardSeq = _guardSeq;
    if (options.complete) {
        options.lastRootEtag = _listings.constFirst().self.etag;
    }
    const auto result = applyListings(_store, _space, _listings, options);
    if (!result.ok) {
        finish({ErrorCode::CannotSynchronize, tr("Could not store the changes of the Space %1").arg(_spaceId), {}}, false);
        return;
    }
    _withheld = result.withheld;
    _followUpNeeded = result.skipped;
    qCInfo(lcFpScanner) << "Scan of Space" << _spaceId
                        << (error                   ? "failed, upserts applied:"
                                   : result.skipped ? "applied in part, changed meanwhile:"
                                                    : "complete:")
                        << _listings.size() << "listings," << (result.changed ? "changes" : "no changes");
    finish(error, result.changed);
}

void RemoteChangeScanner::finish(const Error &error, bool changed)
{
    _running = false;
    _queue.clear();
    _listings.clear();
    Q_EMIT finished(error, changed);
}

} // namespace OCC::FileProvider
