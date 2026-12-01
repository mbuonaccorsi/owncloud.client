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

ApplyResult applyListings(
    ItemStore *store, const SpaceRow &space, const QList<DirectoryListing> &listings, bool recordChildrenEtags, const QString &lastRootEtag)
{
    ApplyResult result;
    const qint64 seqBefore = store->currentSeq();

    ItemStore::Transaction transaction(*store);
    QSet<QString> seen;

    for (const auto &listing : listings) {
        seen.insert(listing.dirId);

        // the self entry
        if (const auto existing = store->item(listing.dirId)) {
            // built from the existing row: the name and parent stay the store's (a listing is by path)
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
        } else {
            qCWarning(lcFpScanner) << "Listed directory" << listing.dirId << "has no live row";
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
            if (store->upsert(rowFor(child, space.spaceId, listing.dirId)) < 0) {
                return result;
            }
            seen.insert(child.id);
        }
        result.withheld.insert(listing.dirId, withheld);
    }

    // after all upserts: an id that reappeared in another listed directory moved
    for (const auto &listing : listings) {
        if (!listing.withChildren) {
            continue;
        }
        for (const auto &stored : store->children(listing.dirId, {}, -1)) {
            if (!seen.contains(stored.id)) {
                qCInfo(lcFpScanner) << "Gone from the server:" << stored.id << stored.name;
                if (store->tombstoneSubtree(stored.id) < 0) {
                    return result;
                }
            }
        }
        if (recordChildrenEtags) {
            // false for a vanished row; a database error fails the transaction
            std::ignore = store->setChildrenEtag(listing.dirId, listing.self.etag);
        }
    }

    if (!lastRootEtag.isNull()) {
        auto row = store->space(space.spaceId);
        if (!row) {
            qCWarning(lcFpScanner) << "No row for Space" << space.spaceId;
            return result;
        }
        row->lastRootEtag = lastRootEtag;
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
    auto job = new RemoteListingJob(_account, _space.davUrl, relPath, PropfindJob::Depth::One, this);
    _job = job;
    connect(job, &RemoteListingJob::finished, this, [this, relPath, dirId](const Error &error, const RemoteItem &self, const QList<RemoteItem> &children) {
        _job.clear();
        onListed(relPath, dirId, error, self, children);
    });
    job->start();
}

void RemoteChangeScanner::onListed(const QString &relPath, const QString &dirId, const Error &error, const RemoteItem &self, const QList<RemoteItem> &children)
{
    if (error) {
        qCInfo(lcFpScanner) << "Scan of Space" << _spaceId << "failed listing" << relPath << ":" << error.message;
        commit(error);
        return;
    }
    if (self.id != dirId) {
        // the path now names another item: the store's view is out of date, the next pass retries
        commit({ErrorCode::CannotSynchronize, tr("The folder %1 changed on the server during the scan").arg(relPath), {}});
        return;
    }

    const bool isRoot = dirId == _space.rootItemId;
    bool withChildren = true;
    if (isRoot) {
        if (!_space.lastRootEtag.isEmpty() && self.etag == _space.lastRootEtag) {
            qCDebug(lcFpScanner) << "Space" << _spaceId << "unchanged";
            finish({}, false);
            return;
        }
        Q_EMIT walking();
        if (!_running) {
            return;
        }
        // an unlisted root (never enumerated) only gets its new etag, like any unlisted directory
        const auto root = _store->item(dirId);
        withChildren = root && !root->childrenEtag.isNull();
    }
    _listings.append({dirId, self, children, withChildren});

    if (withChildren) {
        for (const auto &child : children) {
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
    const bool complete = !error;
    const auto result = applyListings(_store, _space, _listings, complete, complete ? _listings.constFirst().self.etag : QString());
    if (!result.ok) {
        finish({ErrorCode::CannotSynchronize, tr("Could not store the changes of the Space %1").arg(_spaceId), {}}, false);
        return;
    }
    _withheld = result.withheld;
    qCInfo(lcFpScanner) << "Scan of Space" << _spaceId << (complete ? "complete:" : "partly applied:") << _listings.size() << "listings,"
                        << (result.changed ? "changes" : "no changes");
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
