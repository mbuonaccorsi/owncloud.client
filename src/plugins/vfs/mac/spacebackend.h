// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "itemstore.h"
#include "remotelisting.h"
#include "spaceservice.h"

#include <QMap>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <chrono>
#include <functional>
#include <map>

namespace OCC {
class Account;
}

namespace OCC::FileProvider {

class FileProviderHost;
class RemoteChangeScanner;
class TransferManager;

/** The backend of one Space: the read path (plan §4.2-§4.4) and remote change detection (§4.3).
 *
 * DomainController's SpaceService unless a SpaceServiceFactory is set; constructed after the
 * SpaceRow was written. Serves only the calls routed to it (spaceservice.h). A NoSuchItem reply
 * names the item of the request as missing (Error::missingId). Reads only: writable() stays false,
 * createItem, modifyItem, deleteItem and performAction reply NotPermitted.
 *
 * - start(): a depth-0 listing of the Space root; the root row gets parentId rootContainerId()
 *   and name SpaceRow::folderName (ruling 12), the Space row its rootItemId.
 * - itemForIdentifier(): from the store, no network.
 * - enumerateItems(): the first page lists the directory (depth 1) and applies it in one
 *   transaction (applyListings(), remotechangescanner.h: name clashes withheld, children no
 *   longer listed tombstoned, children_etag recorded; skipped when the directory's children_etag
 *   or live state changed while it was listed; when a listed child directory has changes no scan
 *   walked yet, the directory's children_etag stays and a scan is requested); every page is then served from the store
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
 *   Offline (ServerUnreachable) or Error, emitted on transitions only.
 * - setHostState(): while not Online every new request fails with ServerUnreachable
 *   (NotAuthenticated when SignedOut) and scans wait; SignedOut also ends running transfers.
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

    /// Items per enumerateItems page; at least 1.
    void setPageSize(int pageSize);
    int pageSize() const { return _pageSize; }

    /// The transfers of this Space (e.g. for their timeout and concurrency).
    TransferManager *transferManager() const { return _transfers; }

private:
    /// A request waiting for the network: answered exactly once, by its own path or by stop().
    struct Pending
    {
        /// fetchContents only
        QString transferId;
        /// the listing it waits for, if any
        QPointer<RemoteListingJob> listing;
        std::function<void(const Error &error)> fail;
    };
    using ListingDone = std::function<void(const Error &error, const RemoteItem &self, const QList<RemoteItem> &children)>;

    /// The error a new request gets in the current state; None when it may proceed.
    Error unavailable() const;
    quint64 addPending(std::function<void(const Error &error)> fail, const QString &transferId = {});
    /// Removes a pending request; false when it was answered already (stop()).
    bool takePending(quint64 requestId);
    void list(quint64 requestId, const QString &relPath, PropfindJob::Depth depth, ListingDone done);

    void servePage(const QString &containerId, const QString &afterId, qint64 startSeq, const EnumerateItemsCompletion &completion);
    void onDownloaded(
        quint64 requestId, const QString &id, const Error &error, const QString &etag, qint64 size, qint64 mtime, const ItemCompletion &completion);
    /// Tombstones id (and its subtree) after the server answered 404; signals the working set if that changed anything.
    void forget(const QString &id);
    void signalWorkingSet();

    void runScan();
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
};

} // namespace OCC::FileProvider
