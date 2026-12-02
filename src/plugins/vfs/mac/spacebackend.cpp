// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "spacebackend.h"

#include "fileproviderhost.h"
#include "itemconversion.h"
#include "remotechangescanner.h"
#include "transfermanager.h"

#include "account.h"

#include <QLoggingCategory>

#include <algorithm>
#include <utility>

#include <unistd.h>

using namespace OCC;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcFpSpace, "plugins.vfs.mac.space", QtInfoMsg)

namespace {

void closeDescriptor(int fd)
{
    if (fd >= 0) {
        ::close(fd);
    }
}

/// NoSuchItem naming id as the missing item (the system deletes the item named).
Error noSuchItem(const QString &id)
{
    return {ErrorCode::NoSuchItem, SpaceBackend::tr("The item %1 does not exist").arg(id), {}, id};
}

/// error, naming id as the missing item when it is NoSuchItem (e.g. a 404 from the server).
Error naming(Error error, const QString &id)
{
    if (error.code == ErrorCode::NoSuchItem && error.missingId.isEmpty()) {
        error.missingId = id;
    }
    return error;
}

Error notPermitted()
{
    return {ErrorCode::NotPermitted, SpaceBackend::tr("Changes are not supported yet: this folder is read-only"), {}};
}

QString joinPath(const QString &dir, const QString &name)
{
    return dir.isEmpty() ? name : dir + QLatin1Char('/') + name;
}

}

SpaceBackend::SpaceBackend(Account *account, const SpaceRow &space, ItemStore *store, FileProviderHost *host, QObject *parent)
    : SpaceService(parent)
    , _account(account)
    , _space(space)
    , _store(store)
    , _host(host)
    , _transfers(new TransferManager(this))
    , _scanner(new RemoteChangeScanner(account, space.spaceId, store, this))
    , _retryTimer(new QTimer(this))
{
    _retryTimer->setSingleShot(true);
    connect(_retryTimer, &QTimer::timeout, this, [this] {
        qCInfo(lcFpSpace) << "Retrying the scan of Space" << _space.spaceId;
        requestScan();
    });
    connect(_transfers, &TransferManager::progress, this, [this](const QString &transferId, qint64 done, qint64 total) {
        if (_host && !_stopped) {
            _host->reportTransferProgress(transferId, done, total);
        }
    });
    connect(_scanner, &RemoteChangeScanner::walking, this, [this] { setState(Vfs::BackendState::Busy); });
    connect(_scanner, &RemoteChangeScanner::finished, this, &SpaceBackend::onScanFinished);
}

SpaceBackend::~SpaceBackend()
{
    // the transfers and the scanner are our children: drained here, while we can still take their callbacks
    stop();
}

QString SpaceBackend::spaceId() const
{
    return _space.spaceId;
}

void SpaceBackend::setRetryBackoff(std::chrono::milliseconds first, std::chrono::milliseconds max)
{
    _firstRetry = first;
    _maxRetry = std::max(first, max);
    _nextRetry = _firstRetry;
}

bool SpaceBackend::isRetryScheduled() const
{
    return _retryTimer->isActive();
}

void SpaceBackend::setPageSize(int pageSize)
{
    _pageSize = std::clamp(pageSize, 1, 100000);
}

Error SpaceBackend::unavailable() const
{
    if (_stopped) {
        return {ErrorCode::ServerUnreachable, tr("The Space was shut down"), {}};
    }
    switch (_hostState) {
    case Vfs::HostState::Online:
        return {};
    case Vfs::HostState::SignedOut:
        return {ErrorCode::NotAuthenticated, tr("Signed out of the account"), {}};
    case Vfs::HostState::Offline:
        return {ErrorCode::ServerUnreachable, tr("The server is not reachable"), {}};
    case Vfs::HostState::Paused:
        return {ErrorCode::ServerUnreachable, tr("Synchronization is paused"), {}};
    }
    Q_UNREACHABLE();
}

quint64 SpaceBackend::addPending(std::function<void(const Error &error)> fail, const QString &transferId)
{
    const quint64 requestId = ++_nextRequestId;
    _pending.emplace(requestId, Pending{transferId, {}, std::move(fail)});
    return requestId;
}

bool SpaceBackend::takePending(quint64 requestId)
{
    return _pending.erase(requestId) > 0;
}

void SpaceBackend::list(quint64 requestId, const QString &relPath, PropfindJob::Depth depth, ListingDone done)
{
    auto job = new RemoteListingJob(_account, _space.davUrl, relPath, depth, this);
    const auto it = _pending.find(requestId);
    Q_ASSERT(it != _pending.end());
    it->second.listing = job;
    connect(job, &RemoteListingJob::finished, this,
        [this, requestId, done = std::move(done)](const Error &error, const RemoteItem &self, const QList<RemoteItem> &children) {
            const auto it = _pending.find(requestId);
            if (it == _pending.end()) {
                // answered by stop()
                return;
            }
            it->second.listing.clear();
            done(error, self, children);
        });
    job->start();
}

void SpaceBackend::start(std::function<void(const Error &error, const Item &rootItem)> completion)
{
    if (const auto error = unavailable()) {
        completion(error, {});
        return;
    }
    const quint64 requestId = addPending([completion](const Error &error) { completion(error, {}); });
    list(requestId, QString(), PropfindJob::Depth::Zero, [this, requestId, completion](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
        takePending(requestId);
        if (error) {
            qCWarning(lcFpSpace) << "Could not start Space" << _space.spaceId << ":" << error.message;
            completion(error, {});
            return;
        }

        // the root row: name and parent from the SpaceRow, never the server's (ruling 12)
        const auto existing = _store->item(self.id, /*includeDeleted=*/true);
        StoredItem root;
        if (existing) {
            root = *existing;
        } else {
            root.id = self.id;
            root.size = self.size;
            root.mtime = self.mtime;
            root.shared = self.shared;
        }
        root.spaceId = _space.spaceId;
        root.parentId = rootContainerId();
        root.name = _space.folderName;
        root.isDir = true;
        root.etag = self.etag;
        root.perms = self.perms.toString();

        ItemStore::Transaction transaction(*_store);
        bool ok = _store->upsert(root) >= 0;
        // DomainController wrote the row; only rootItemId is ours
        auto spaceRow = _store->space(_space.spaceId).value_or(_space);
        if (ok && !spaceRow.rootItemId.isEmpty() && spaceRow.rootItemId != self.id) {
            qCWarning(lcFpSpace) << "The root of Space" << _space.spaceId << "changed from" << spaceRow.rootItemId << "to" << self.id;
            ok = _store->tombstoneSubtree(spaceRow.rootItemId) >= 0;
        }
        spaceRow.rootItemId = self.id;
        ok = ok && _store->upsertSpace(spaceRow) && transaction.commit();
        const auto stored = ok ? _store->item(self.id) : std::nullopt;
        if (!stored) {
            completion({ErrorCode::CannotSynchronize, tr("Could not store the root of the Space %1").arg(_space.folderName), {}}, {});
            return;
        }
        _space = spaceRow;
        _started = true;
        qCInfo(lcFpSpace) << "Started Space" << _space.spaceId << "root" << self.id;

        QPointer<SpaceBackend> guard(this);
        completion({}, toItem(*stored, writable()));
        if (guard && _scanQueued) {
            requestScan();
        }
    });
}

void SpaceBackend::stop()
{
    if (_stopped) {
        return;
    }
    qCInfo(lcFpSpace) << "Stopping Space" << _space.spaceId << "with" << _pending.size() << "pending requests";
    _stopped = true;
    _scanQueued = false;
    _retryTimer->stop();
    _scanner->abort();

    // silence everything first; the completions may do anything, also destroy us
    auto pending = std::exchange(_pending, {});
    for (auto &[requestId, request] : pending) {
        if (request.listing) {
            request.listing->disconnect(this);
            request.listing->abort();
        }
    }
    const Error error{ErrorCode::ServerUnreachable, tr("The Space was shut down"), {}};
    // their callbacks find nothing pending; the descriptors are closed
    _transfers->abortAll(error);
    for (auto &[requestId, request] : pending) {
        request.fail(error);
    }
}

void SpaceBackend::setHostState(Vfs::HostState state)
{
    if (_hostState == state) {
        return;
    }
    qCInfo(lcFpSpace) << "Space" << _space.spaceId << "host state" << state;
    _hostState = state;
    if (state == Vfs::HostState::SignedOut) {
        // transfers parked for credentials would otherwise wait for their watchdog
        _transfers->abortAll({ErrorCode::NotAuthenticated, tr("Signed out of the account"), {}});
    }
    if (_scanQueued) {
        requestScan();
    }
}

void SpaceBackend::requestScan()
{
    if (_stopped) {
        return;
    }
    _scanQueued = true;
    if (!_started || _hostState != Vfs::HostState::Online || _scanner->isRunning()) {
        // runs when start() succeeded, the host is back online, or the running pass ended
        return;
    }
    runScan();
}

void SpaceBackend::runScan()
{
    // this pass is the retry; it schedules the next one if it fails too
    _retryTimer->stop();
    _scanQueued = false;
    _scanner->start();
}

void SpaceBackend::onScanFinished(const Error &error, bool changed)
{
    if (_stopped) {
        return;
    }
    recordWithheld(_scanner->lastWithheld());
    if (_scanner->followUpNeeded()) {
        // the pass skipped what changed while it walked
        _scanQueued = true;
    }
    if (changed) {
        signalWorkingSet();
    }
    if (error && error.code != ErrorCode::NotAuthenticated) {
        // nothing else rescans a quiet Space: SpacesManager only reports a new drive etag
        qCInfo(lcFpSpace) << "Scan of Space" << _space.spaceId << "incomplete, retrying in" << _nextRetry.count() << "ms";
        _retryTimer->start(_nextRetry);
        _nextRetry = std::min(2 * _nextRetry, _maxRetry);
    } else if (!error && !_scanner->followUpNeeded()) {
        _nextRetry = _firstRetry;
    }
    if (!error) {
        setState(Vfs::BackendState::Idle);
    } else if (error.code == ErrorCode::ServerUnreachable) {
        setState(Vfs::BackendState::Offline, error.message);
    } else {
        setState(Vfs::BackendState::Error, error.message);
    }

    QPointer<SpaceBackend> guard(this);
    Q_EMIT scanFinished(error);
    if (guard && _scanQueued) {
        requestScan();
    }
}

void SpaceBackend::setState(Vfs::BackendState state, const QString &message)
{
    if (_stopped || (_state == state && _stateMessage == message)) {
        return;
    }
    _state = state;
    _stateMessage = message;
    Q_EMIT stateChanged(state, message);
}

void SpaceBackend::recordWithheld(const QMap<QString, QStringList> &withheld)
{
    for (auto it = withheld.cbegin(); it != withheld.cend(); ++it) {
        if (it.value().isEmpty()) {
            _withheld.remove(it.key());
        } else {
            _withheld.insert(it.key(), it.value());
        }
    }
}

QStringList SpaceBackend::withheldNames() const
{
    QStringList out;
    for (auto it = _withheld.cbegin(); it != _withheld.cend(); ++it) {
        const auto dirPath = _store->relativePath(it.key());
        if (!dirPath) {
            continue;
        }
        for (const auto &name : it.value()) {
            out.append(joinPath(*dirPath, name));
        }
    }
    out.sort();
    return out;
}

void SpaceBackend::signalWorkingSet()
{
    if (_host && !_stopped) {
        _host->signalEnumerator(workingSetId());
    }
}

void SpaceBackend::forget(const QString &id)
{
    if (id == _space.rootItemId) {
        // the Space itself: SpacesManager and DomainController decide about it
        return;
    }
    qCInfo(lcFpSpace) << "Gone from the server:" << id;
    if (_store->tombstoneSubtree(id) > 0) {
        signalWorkingSet();
    }
}

void SpaceBackend::itemForIdentifier(const QString &id, ItemCompletion completion)
{
    if (const auto error = unavailable()) {
        completion(error, {});
        return;
    }
    const auto row = _store->item(id);
    if (!row) {
        completion(noSuchItem(id), {});
        return;
    }
    completion({}, toItem(*row, writable()));
}

void SpaceBackend::enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion)
{
    if (const auto error = unavailable()) {
        completion(error, {}, {});
        return;
    }

    if (!page.isEmpty()) {
        // a later page: from the store only
        QByteArray storeUuid;
        qint64 startSeq = 0;
        QString lastId;
        if (!decodePageToken(page, &storeUuid, &startSeq, &lastId) || storeUuid != _store->storeUuid().toUtf8() || lastId.isEmpty()) {
            completion({ErrorCode::PageExpired, tr("The page is no longer valid"), {}}, {}, {});
            return;
        }
        servePage(containerId, lastId, startSeq, completion);
        return;
    }

    const auto container = _store->item(containerId);
    const auto relPath = container ? _store->relativePath(containerId) : std::nullopt;
    if (!container || !relPath) {
        completion(noSuchItem(containerId), {}, {});
        return;
    }
    if (!container->isDir) {
        // a document's enumerator observes the document itself
        completion({}, {toItem(*container, writable())}, {});
        return;
    }

    // the directory as it is now: the listing is skipped if it changes meanwhile (e.g. a scan commits)
    DirectoryListing listing;
    listing.dirId = containerId;
    listing.guarded = true;
    listing.listedLive = true;
    listing.listedChildrenEtag = container->childrenEtag;

    const quint64 requestId = addPending([completion](const Error &error) { completion(error, {}, {}); });
    list(requestId, *relPath, PropfindJob::Depth::One,
        [this, requestId, containerId, listing, completion](const Error &error, const RemoteItem &self, const QList<RemoteItem> &children) mutable {
            takePending(requestId);
            if (error) {
                if (error.code == ErrorCode::NoSuchItem) {
                    // maybe renamed or moved rather than deleted: a scan decides, nothing is tombstoned here
                    requestScan();
                }
                completion(naming(error, containerId), {}, {});
                return;
            }
            if (self.id != containerId) {
                // the path names another item now: the store is behind, a scan catches up
                qCWarning(lcFpSpace) << "Listing" << containerId << "found" << self.id << "at its path";
                requestScan();
                completion({ErrorCode::CannotSynchronize, tr("The folder changed on the server, please try again"), {}}, {}, {});
                return;
            }
            listing.self = self;
            listing.children = children;
            const auto result = applyListings(_store, _space, {listing}, ApplyOptions{});
            if (!result.ok) {
                completion({ErrorCode::CannotSynchronize, tr("Could not store the folder listing"), {}}, {}, {});
                return;
            }
            if (result.skipped) {
                // the store has a newer view of the directory than this listing: serve that
                qCInfo(lcFpSpace) << "The listing of" << containerId << "is older than the store's; serving the store";
                servePage(containerId, QString(), _store->currentSeq(), completion);
                return;
            }
            recordWithheld(result.withheld);
            if (result.changed) {
                signalWorkingSet();
            }
            if (result.childrenEtagHeld) {
                // a listed directory below changed: only a scan walks there
                requestScan();
            }
            servePage(containerId, QString(), _store->currentSeq(), completion);
        });
}

void SpaceBackend::servePage(const QString &containerId, const QString &afterId, qint64 startSeq, const EnumerateItemsCompletion &completion)
{
    auto rows = _store->children(containerId, afterId, _pageSize + 1);
    const bool more = rows.size() > _pageSize;
    if (more) {
        rows.resize(_pageSize);
    }
    QList<Item> items;
    items.reserve(rows.size());
    for (const auto &row : std::as_const(rows)) {
        items.append(toItem(row, writable()));
    }
    QByteArray nextPage;
    if (more) {
        nextPage = encodePageToken(_store->storeUuid().toUtf8(), startSeq, rows.constLast().id);
    } else if (_store->currentSeq() != startSeq) {
        // something changed while the pages were served: the change feed has it
        signalWorkingSet();
    }
    completion({}, items, nextPage);
}

void SpaceBackend::fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion completion)
{
    if (const auto error = unavailable()) {
        closeDescriptor(fd);
        completion(error, {});
        return;
    }
    const auto row = _store->item(id);
    const auto relPath = row ? _store->relativePath(id) : std::nullopt;
    if (!row || !relPath) {
        closeDescriptor(fd);
        completion(noSuchItem(id), {});
        return;
    }
    if (row->isDir) {
        closeDescriptor(fd);
        completion({ErrorCode::CannotSynchronize, tr("%1 is a folder").arg(row->name), {}}, {});
        return;
    }
    if (!requestedVersion.isEmpty() && requestedVersion != versionOf(*row).contentVersion) {
        // whatever the server has now is fine (plan §4.4): the reply carries its version
        qCInfo(lcFpSpace) << "Fetching the current version of" << id << "instead of" << requestedVersion;
    }

    const quint64 requestId = addPending([completion](const Error &error) { completion(error, {}); }, transferId);
    _transfers->download(_account, _space.davUrl, *relPath, fd, QString(), transferId,
        [this, requestId, id, completion](const Error &error, const QString &etag, qint64 size, qint64 mtime, const QByteArray &) {
            // the transmission checksum is never stored: contentVersion comes from oc:checksums
            if (!_pending.count(requestId)) {
                // answered by stop()
                return;
            }
            onDownloaded(requestId, id, error, etag, size, mtime, completion);
        });
}

void SpaceBackend::onDownloaded(
    quint64 requestId, const QString &id, const Error &error, const QString &etag, qint64 size, qint64 mtime, const ItemCompletion &completion)
{
    if (error) {
        takePending(requestId);
        if (error.code == ErrorCode::NoSuchItem) {
            forget(id);
        }
        completion(naming(error, id), {});
        return;
    }
    const auto row = _store->item(id);
    const auto relPath = row ? _store->relativePath(id) : std::nullopt;
    if (!row || !relPath) {
        takePending(requestId);
        completion(noSuchItem(id), {});
        return;
    }
    if (etag == row->etag) {
        // the version the store knows: leave the row alone
        takePending(requestId);
        completion({}, toItem(*row, writable()));
        return;
    }

    // a newer version than the store knows: learn its metadata (checksum, perms) before replying
    qCInfo(lcFpSpace) << "Downloaded" << id << "at etag" << etag << ", the store has" << row->etag;
    list(requestId, *relPath, PropfindJob::Depth::Zero,
        [this, requestId, id, etag, size, mtime, completion](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
            takePending(requestId);
            if (error.code == ErrorCode::Cancelled) {
                completion(error, {});
                return;
            }
            if (error.code == ErrorCode::NoSuchItem) {
                forget(id);
                completion(naming(error, id), {});
                return;
            }
            const auto row = _store->item(id);
            if (!row) {
                completion(noSuchItem(id), {});
                return;
            }
            if (error) {
                // the bytes are fine: describe what was written, from the GET's headers, without storing it
                StoredItem written = *row;
                written.etag = etag;
                written.size = size;
                if (mtime > 0) {
                    written.mtime = mtime;
                }
                written.checksum.clear();
                completion({}, toItem(written, writable()));
                return;
            }
            if (self.id != id) {
                qCWarning(lcFpSpace) << "Download of" << id << "found" << self.id << "at its path";
                requestScan();
                completion({ErrorCode::CannotSynchronize, tr("The file changed on the server during the download"), {}}, {});
                return;
            }

            StoredItem updated = *row;
            updated.isDir = self.isDir;
            updated.size = self.size;
            updated.mtime = self.mtime;
            updated.etag = self.etag;
            updated.checksum = self.checksumHeader;
            updated.perms = self.perms.toString();
            updated.shared = self.shared;
            const qint64 seq = _store->upsert(updated);
            const auto stored = seq >= 0 ? _store->item(id) : std::nullopt;
            if (!stored) {
                completion({ErrorCode::CannotSynchronize, tr("Could not store the downloaded file's details"), {}}, {});
                return;
            }
            if (seq > 0) {
                signalWorkingSet();
            }
            if (self.etag != etag) {
                // changed again since the GET: the bytes are not the listed version
                completion({ErrorCode::CannotSynchronize, tr("The file changed on the server during the download"), {}}, {});
                return;
            }
            completion({}, toItem(*stored, writable()));
        });
}

void SpaceBackend::createItem(const Item &, quint64, int fd, quint64, const QString &, WriteCompletion completion)
{
    closeDescriptor(fd);
    completion(notPermitted(), {}, 0, false);
}

void SpaceBackend::modifyItem(const Item &, const ItemVersion &, quint64, int fd, quint64, const QString &, WriteCompletion completion)
{
    closeDescriptor(fd);
    completion(notPermitted(), {}, 0, false);
}

void SpaceBackend::deleteItem(const QString &, const ItemVersion &, quint64, ErrorCompletion completion)
{
    completion(notPermitted());
}

void SpaceBackend::performAction(const QString &, const QStringList &, ErrorCompletion completion)
{
    completion(notPermitted());
}

void SpaceBackend::cancelTransfer(const QString &transferId)
{
    QPointer<SpaceBackend> guard(this);
    // a download still running: its completion reports Cancelled
    _transfers->cancel(transferId);
    if (!guard) {
        return;
    }
    // a fetch past its download, waiting for the listing of the new version
    QList<QPointer<RemoteListingJob>> listings;
    for (const auto &[requestId, request] : _pending) {
        if (request.transferId == transferId && request.listing) {
            listings.append(request.listing);
        }
    }
    for (const auto &listing : std::as_const(listings)) {
        if (listing) {
            // finished(Cancelled), synchronously
            listing->abort();
        }
    }
}
