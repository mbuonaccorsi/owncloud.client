// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "spacebackend.h"

#include "conflictpolicy.h"
#include "fileproviderhost.h"
#include "itemconversion.h"
#include "remotechangescanner.h"
#include "transfermanager.h"

#include "abstractnetworkjob.h"
#include "account.h"
#include "common/checksums.h"
#include "common/utility.h"
#include "creds/abstractcredentials.h"
#include "csync_exclude.h"
#include "networkjobs.h"
#include "propagateremotedelete.h"
#include "propagateremotemove.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFutureWatcher>
#include <QLoggingCategory>
#include <QPromise>
#include <QThreadPool>

#include <algorithm>
#include <utility>

#include <sys/stat.h>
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

/** A children_etag that no server etag equals: the folder counts as listed (opened), but the next scan that reaches it and a
 * recursive delete of it list it again. For a folder MKCOL created without an etag, and one whose listing is no longer trusted.
 */
QString toBeListedAgain()
{
    return QStringLiteral("<to be listed again>");
}

/// The item could not be recorded (a database error, or its parent is gone meanwhile): the system retries.
Error storeFailed()
{
    return {ErrorCode::CannotSynchronize, SpaceBackend::tr("Could not record the item, please try again"), {}};
}

QString joinPath(const QString &dir, const QString &name)
{
    return dir.isEmpty() ? name : dir + QLatin1Char('/') + name;
}

QString lastSegment(const QString &path)
{
    return path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
}

/** The copy name for attempt n: copyName itself for 0, else with " (n+1)" before the extension name had
 * ("a (conflicted copy …) (2).txt").
 */
QString numberedName(const QString &name, const QString &copyName, int attempt)
{
    if (attempt <= 0) {
        return copyName;
    }
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    const QString extension = dot > 0 ? name.mid(dot) : QString();
    const QString number = QStringLiteral(" (%1)").arg(attempt + 1);
    if (!extension.isEmpty() && copyName.endsWith(extension)) {
        return copyName.chopped(extension.size()) + number + extension;
    }
    return copyName + number;
}

/// The time a conflict name is made from: the local content's mtime, else now (seconds since the epoch).
qint64 conflictTime(qint64 mtime)
{
    return mtime > 0 ? mtime : QDateTime::currentSecsSinceEpoch();
}

/// A name the server can store as one path segment.
bool isStorableName(const QString &name)
{
    return !name.isEmpty() && name != QLatin1String(".") && name != QLatin1String("..") && !name.contains(QLatin1Char('/'));
}

/// The size of the file behind fd; 0 when unknown.
qint64 sizeOf(int fd)
{
    struct stat info = {};
    return fd >= 0 && ::fstat(fd, &info) == 0 ? static_cast<qint64>(info.st_size) : 0;
}

/// The modification time (seconds since the epoch) of the file behind fd; 0 when unknown.
qint64 mtimeOf(int fd)
{
    struct stat info = {};
    return fd >= 0 && ::fstat(fd, &info) == 0 ? static_cast<qint64>(info.st_mtimespec.tv_sec) : 0;
}

/// A network job that knows its current reply, to tell one parked in the JobQueue for a credential
/// refresh (its reply finished, no finishedSignal yet) from one that is running or not sent yet.
class ReplyTracking
{
public:
    bool isParked() const { return _currentReply && _currentReply->isFinished(); }

protected:
    void track(QNetworkReply *reply) { _currentReply = reply; }

private:
    QPointer<QNetworkReply> _currentReply;
};

template <typename Job>
class Tracked : public Job, public ReplyTracking
{
public:
    using Job::Job;

protected:
    void newReplyHook(QNetworkReply *reply) override
    {
        Job::newReplyHook(reply);
        track(reply);
    }
};

/// A DELETE with an optional If-Match (DeleteJob sends none).
class ConditionalDeleteJob : public DeleteJob
{
public:
    ConditionalDeleteJob(Account *account, const QUrl &url, const QString &path, const QString &ifMatchEtag)
        : DeleteJob(account, url, path)
        , _ifMatchEtag(Utility::normalizeEtag(ifMatchEtag))
    {
    }

    void start() override
    {
        QNetworkRequest request;
        if (!_ifMatchEtag.isEmpty()) {
            // quoted, as the server sends its etags
            request.setRawHeader("If-Match", QStringLiteral("\"%1\"").arg(_ifMatchEtag).toUtf8());
        }
        sendRequest("DELETE", request);
        AbstractNetworkJob::start();
    }

private:
    const QString _ifMatchEtag;
};

}

/** One MKCOL, MOVE or DELETE, with the lifecycle of RemoteListingJob (remotelisting.h).
 *
 * done runs exactly once, on the main thread, never from start(); the request then deletes itself.
 * done may delete the request or its parent. abort() runs done at once with Cancelled; discard()
 * and destruction end the request without running done. A 2xx is success (WriteReply carries
 * OC-FileId and the etag); anything else maps as errorForFailedRequest() (remotelisting.h), with
 * the status in WriteReply for the caller's own mapping (405, 409, 412).
 * Credentials and the watchdog as for listings: a job parked for a failed credential refresh ends
 * with NotAuthenticated (signed out) or ServerUnreachable; no reply within watchdogInterval() ends it too.
 */
class SpaceBackend::WriteJob : public QObject
{
public:
    explicit WriteJob(QObject *parent)
        : QObject(parent)
    {
    }

    ~WriteJob() override
    {
        // emits nothing
        _done = nullptr;
        release();
    }

    /// Runs job (not parented: it is deleted here, at once or later); isParked tells whether it waits in the JobQueue.
    void start(Account *account, AbstractNetworkJob *job, std::function<bool()> isParked, WriteDone done)
    {
        Q_ASSERT(account && !_job && !_finished);
        _account = account;
        _job = job;
        _isParked = std::move(isParked);
        _done = std::move(done);
        connect(job, &AbstractNetworkJob::finishedSignal, this, [this] {
            const CallbackScope scope(this);
            onFinished();
        });
        // AbstractNetworkJob deletes itself without finishedSignal when the account is gone mid-way
        // or when aborted before it was ever sent (queued for credentials, then JobQueue::clear())
        connect(job, &QObject::destroyed, this, [this] {
            const CallbackScope scope(this);
            finish(interrupted(SpaceBackend::tr("The request was interrupted")), {});
        });
        if (auto credentials = account->credentials()) {
            // as RemoteListingJob: only a job parked for the failed refresh is dead now
            _authFailedConnection = connect(credentials, &AbstractCredentials::authenticationFailed, this, [this] {
                const CallbackScope scope(this);
                if (!_job || !_isParked()) {
                    return;
                }
                const auto credentials = _account ? _account->credentials() : nullptr;
                if (credentials && credentials->ready()) {
                    finish({ErrorCode::ServerUnreachable, SpaceBackend::tr("The credentials could not be refreshed"), {}}, {});
                } else {
                    finish({ErrorCode::NotAuthenticated, SpaceBackend::tr("The credentials were rejected"), {}}, {});
                }
            });
        }
        _watchdog = new QTimer;
        _watchdog->setSingleShot(true);
        _watchdog->setInterval(watchdogInterval(AbstractNetworkJob::httpTimeout));
        connect(_watchdog, &QTimer::timeout, this, [this] {
            qCWarning(lcFpSpace) << "A request didn't finish within" << _watchdog->interval() << "ms";
            finish(interrupted(SpaceBackend::tr("Connection timed out")), {});
        });
        _watchdog->start();
        job->start();
    }

    void abort() { finish({ErrorCode::Cancelled, SpaceBackend::tr("The request was cancelled"), {}}, {}); }

    /// Ends the request without running done.
    void discard()
    {
        _done = nullptr;
        finish({}, {});
    }

private:
    /// Marks code running inside a signal of the network job or of the credentials: the job is then deleted later.
    class CallbackScope
    {
    public:
        explicit CallbackScope(WriteJob *owner)
            : _owner(owner)
        {
            ++owner->_callbackDepth;
        }
        ~CallbackScope()
        {
            // done may have destroyed the owner
            if (_owner) {
                --_owner->_callbackDepth;
            }
        }

    private:
        QPointer<WriteJob> _owner;
    };

    Error interrupted(const QString &message) const
    {
        if (credentialsPending(_account)) {
            return {ErrorCode::NotAuthenticated, SpaceBackend::tr("The request is waiting for credentials"), {}};
        }
        return {ErrorCode::ServerUnreachable, message, {}};
    }

    void onFinished()
    {
        QNetworkReply *reply = _job->reply();
        WriteReply out;
        out.httpStatus = _job->httpStatusCode();
        if (reply->error() != QNetworkReply::NoError) {
            const QString message = out.httpStatus >= 400 ? _job->errorStringParsingBody() : _job->errorString();
            finish(errorForFailedRequest(reply->error(), out.httpStatus, _job->timedOut(), message), out);
            return;
        }
        if (out.httpStatus / 100 != 2) {
            // the AccessManager doesn't follow redirects
            finish(errorForFailedRequest(QNetworkReply::NoError, out.httpStatus, false,
                       SpaceBackend::tr("Unexpected reply %1 from the server (Location: %2)")
                           .arg(QString::number(out.httpStatus), QString::fromUtf8(reply->rawHeader("Location")))),
                out);
            return;
        }
        out.fileId = QString::fromUtf8(reply->rawHeader("OC-FileId"));
        // as getEtagFromReply() (owncloudpropagator_p.h)
        QByteArray etag = reply->rawHeader("OC-ETag");
        if (etag.isEmpty()) {
            etag = reply->rawHeader("ETag");
        }
        out.etag = Utility::normalizeEtag(QString::fromUtf8(etag));
        finish({}, out);
    }

    /// Drops the credentials connection, the watchdog and the network job.
    void release()
    {
        disconnect(_authFailedConnection);
        if (_watchdog) {
            // we may be inside its timeout()
            _watchdog->disconnect(this);
            _watchdog->stop();
            _watchdog->deleteLater();
            _watchdog.clear();
        }
        if (_job) {
            QPointer<AbstractNetworkJob> job = _job;
            _job.clear();
            job->disconnect(this);
            // a running request ends now; a finished reply (e.g. a 401 parked in the JobQueue) ignores this
            job->abort();
            if (job) {
                if (_callbackDepth > 0) {
                    // inside the job's signal: deleting it there is a use after free
                    job->deleteLater();
                } else {
                    // at once, so that a parked job is gone from the JobQueue before it can be retried
                    delete job.data();
                }
            }
        }
    }

    void finish(const Error &error, const WriteReply &reply)
    {
        if (_finished) {
            return;
        }
        _finished = true;
        release();
        // done may delete us or our parent
        QPointer<WriteJob> self(this);
        if (auto done = std::exchange(_done, {})) {
            done(error, reply);
        }
        if (self) {
            deleteLater();
        }
    }

    QPointer<Account> _account;
    QPointer<AbstractNetworkJob> _job;
    std::function<bool()> _isParked;
    WriteDone _done;
    QPointer<QTimer> _watchdog;
    QMetaObject::Connection _authFailedConnection;
    int _callbackDepth = 0;
    bool _finished = false;
};

/// The read-only walk of a folder before its recursive delete (see walkBeforeDelete()).
struct SpaceBackend::DeleteWalk
{
    StoredItem folder;
    ItemVersion baseVersion;
    /// the folders still to list: (Space-relative path, id)
    QList<std::pair<QString, QString>> queue;
    int folders = 0;
    int entries = 0;
    /// the folder's etag from its own listing: the DELETE's If-Match
    QString folderEtag;
};

/// The state of one createItem or modifyItem: its descriptor and completion.
struct SpaceBackend::Write
{
    quint64 requestId = 0;
    QString transferId;
    /// the contents, -1 for none; owned, each upload gets a dup()
    int fd = -1;
    /// the contents' modification time (X-OC-Mtime, the conflict copy's name), seconds since the epoch
    qint64 mtime = 0;
    /// modifyItem: the content version the local edit started from (empty: unknown); the request's options
    QByteArray baseContentVersion;
    quint64 options = 0;
    /// createItem
    bool isCreate = false;
    /// modifyItem: the edit was sent again once after the item seemed gone (see onEditOfDeleted())
    bool editRetried = false;
    /// modifyItem: the parent and name the system has the item at (with the request's changes)
    QString requestedParentId;
    QString requestedName;
    /** modifyItem: the item's id. A reply under another id (an edit of a deleted file, onEditOfDeleted(); a conflict whose
     * server item at the path has another id) makes the system merge the item away; if the store has the id live after all (a
     * listing found it elsewhere, e.g. moved by another user), it is announced again.
     */
    QString supersededId;
    /// PUTs that must not overwrite and found the name taken (412): bounded by MaxNameTakenRetries
    int nameTakenRetries = 0;
    /** createItem, or a rename or move, that found its name taken on the server by another item and took a conflict name
     * (ruling 6a): that item, announced after a successful reply (revealTaken()), when the system has the local item under
     * its new name
     */
    std::optional<StoredItem> taken;
    /// the item a NoSuchItem without Error::missingId names (the extension's rule): the parent of a create, the new parent
    /// of a move to another folder, else the item modified
    QString impliedMissingId;
    WriteCompletion completion;

    Write() = default;
    ~Write() { close(); }
    Q_DISABLE_COPY_MOVE(Write)

    void close() { closeDescriptor(std::exchange(fd, -1)); }

    /// Closes the descriptor, then completes once.
    void complete(const Error &error, const Item &item, bool shouldFetchContent)
    {
        close();
        if (auto done = std::exchange(completion, {})) {
            done(error, item, 0, shouldFetchContent);
        }
    }
};

SpaceBackend::SpaceBackend(Account *account, const SpaceRow &space, ItemStore *store, FileProviderHost *host, QObject *parent)
    : SpaceService(parent)
    , _account(account)
    , _space(space)
    , _store(store)
    , _host(host)
    , _transfers(new TransferManager(this))
    , _scanner(new RemoteChangeScanner(account, space.spaceId, store, this))
    , _retryTimer(new QTimer(this))
    , _fullPassTimer(new QTimer(this))
{
    _fullPassTimer->setInterval(DefaultFullPassInterval);
    connect(_fullPassTimer, &QTimer::timeout, this, &SpaceBackend::onFullPassDue);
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

void SpaceBackend::setFullPassInterval(std::chrono::milliseconds interval)
{
    _fullPassTimer->setInterval(std::max(interval, std::chrono::milliseconds(1)));
    if (_fullPassTimer->isActive()) {
        _fullPassTimer->start();
    }
}

void SpaceBackend::onFullPassDue()
{
    qCInfo(lcFpSpace) << "A full scan of Space" << _space.spaceId << "is due";
    _fullPassDue = true;
    requestScan();
}

QString SpaceBackend::actionPinId()
{
    return QString::fromLatin1(ActionId::Pin);
}

QString SpaceBackend::actionUnpinId()
{
    return QString::fromLatin1(ActionId::Unpin);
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

Error SpaceBackend::writeUnavailable() const
{
    if (const auto error = unavailable()) {
        return error;
    }
    if (!_started || !_account) {
        return {ErrorCode::ServerUnreachable, tr("The Space is not connected to the server yet"), {}};
    }
    return {};
}

quint64 SpaceBackend::addPending(std::function<void(const Error &error)> fail, const QString &transferId)
{
    const quint64 requestId = ++_nextRequestId;
    _pending.emplace(requestId, Pending{transferId, {}, {}, std::move(fail)});
    return requestId;
}

bool SpaceBackend::takePending(quint64 requestId)
{
    return _pending.erase(requestId) > 0;
}

void SpaceBackend::endPending(quint64 requestId, const Error &error)
{
    const auto it = _pending.find(requestId);
    if (it == _pending.end()) {
        return;
    }
    Pending request = std::move(it->second);
    _pending.erase(it);
    if (request.listing) {
        request.listing->disconnect(this);
        request.listing->abort();
    }
    if (request.write) {
        request.write->discard();
    }
    request.fail(error);
}

void SpaceBackend::abortPending(const Error &error)
{
    // silence everything first; the completions may do anything, also destroy us
    auto pending = std::exchange(_pending, {});
    for (auto &[requestId, request] : pending) {
        if (request.listing) {
            request.listing->disconnect(this);
            request.listing->abort();
        }
        if (request.write) {
            request.write->discard();
        }
    }
    // their callbacks find nothing pending; the descriptors are closed
    _transfers->abortAll(error);
    for (auto &[requestId, request] : pending) {
        request.fail(error);
    }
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
        // interrupted TUS uploads continue where the server stopped, also after a restart
        _transfers->setResumeStore(_store, _space.spaceId);
        if (!_fullPassTimer->isActive()) {
            _fullPassTimer->start();
        }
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
    _fullPassTimer->stop();
    _scanner->abort();
    abortPending({ErrorCode::ServerUnreachable, tr("The Space was shut down"), {}});
}

void SpaceBackend::setHostState(Vfs::HostState state)
{
    if (_hostState == state) {
        return;
    }
    qCInfo(lcFpSpace) << "Space" << _space.spaceId << "host state" << state;
    _hostState = state;
    if (state != Vfs::HostState::Online && !_stopped) {
        // what is in flight ends now (requests parked for credentials would otherwise wait for
        // their watchdog); a running pass runs again once Online
        if (_scanner->isRunning()) {
            _scanner->abort();
            _scanQueued = true;
        }
        QPointer<SpaceBackend> guard(this);
        abortPending(unavailable());
        if (!guard) {
            return;
        }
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
    _runningFullPass = _fullPassDue;
    _scanner->start(_runningFullPass);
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
    // what a guard skipped is the normal follow-up's: the etags were not trusted once, that is what was due
    if (std::exchange(_runningFullPass, false) && !error) {
        qCInfo(lcFpSpace) << "Full scan of Space" << _space.spaceId << "done";
        _fullPassDue = false;
    }
    if (changed) {
        signalWorkingSet();
    }
    if (!error) {
        // the store has caught up with the server: what the system dropped and the store has is announced again
        announceDropped();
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
    } else if (error.code == ErrorCode::ServerUnreachable || error.code == ErrorCode::NotAuthenticated) {
        // as DomainController maps a failed start: signed out is not an error of the folder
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

void SpaceBackend::afterError(const Error &error, const QString &impliedId)
{
    if (_stopped) {
        return;
    }
    if (error.code == ErrorCode::DeletionRejected && error.item) {
        // the system takes the reply's item; a change it got before may be newer: it gets the current one after it
        if (_store->touch({error.item->id}) > 0) {
            signalWorkingSet();
        }
        return;
    }
    if (error.code != ErrorCode::NoSuchItem) {
        return;
    }
    const QString id = error.missingId.isEmpty() ? impliedId : error.missingId;
    if (id.isEmpty() || !_store->item(id) || !_store->relativePath(id)) {
        // gone here too: the system and the store agree
        return;
    }
    // the system drops it with what it has below it, the store has them: where they are now, a scan tells (what is below may
    // have moved out by then, so each is noted)
    qCInfo(lcFpSpace) << "The system drops" << id << "which the store has: announced again after the next scan";
    for (const auto &row : _store->subtreeChangedAfter(id, -1)) {
        _droppedLive.insert(row.id);
    }
    if (!_scanner->isRunning()) {
        // a pass running now ends after this reply: it announces the item
        requestScan();
    }
}

void SpaceBackend::announceDropped()
{
    if (_droppedLive.isEmpty() || unavailable() || !_account) {
        // the next complete pass
        return;
    }
    const auto dropped = std::exchange(_droppedLive, {});
    // the items as the store has them now, each checked at its place once: a noted item whose folder is noted too goes with it
    QStringList roots;
    for (const auto &id : dropped) {
        const auto row = _store->item(id);
        if (!row || !_store->relativePath(id)) {
            // gone, or below a folder that is: the system has it right
            continue;
        }
        if (!dropped.contains(row->parentId) || !_store->relativePath(row->parentId)) {
            roots.append(id);
        }
    }
    for (const auto &id : std::as_const(roots)) {
        const auto relPath = _store->relativePath(id);
        if (!relPath) {
            continue;
        }
        // the store may be stale where no scan looks (below a folder nobody listed): only what the server has there comes back
        const quint64 requestId = addPending([this, id](const Error &) {
            // ended by stop() or leaving Online: the next complete pass
            _droppedLive.insert(id);
        });
        list(requestId, *relPath, PropfindJob::Depth::Zero, [this, requestId, id](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
            takePending(requestId);
            if (error && error.code != ErrorCode::NoSuchItem) {
                _droppedLive.insert(id);
                return;
            }
            if (error || self.id != id) {
                // not at its place: gone, or moved where no scan sees it (as a scan would take it), like the system did
                qCInfo(lcFpSpace) << "Dropped" << id << "is not at its place on the server any more";
                forget(id);
                return;
            }
            // parents first: by path
            QMap<QString, QString> byPath;
            for (const auto &row : _store->subtreeChangedAfter(id, -1)) {
                if (const auto path = _store->relativePath(row.id)) {
                    byPath.insert(*path, row.id);
                }
            }
            const QStringList ids = byPath.values();
            qCInfo(lcFpSpace) << "Announcing" << ids.size() << "items again that the system dropped";
            if (!ids.isEmpty() && _store->touch(ids) > 0) {
                signalWorkingSet();
            }
        });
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

void SpaceBackend::enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion reply)
{
    const EnumerateItemsCompletion completion = [this, containerId, reply = std::move(reply)](
                                                    const Error &error, const QList<Item> &items, const QByteArray &nextPage) {
        QPointer<SpaceBackend> guard(this);
        reply(error, items, nextPage);
        if (guard && error) {
            afterError(error, containerId);
        }
    };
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
    // rows written meanwhile (a write, a fetch) are newer than this listing: they are left alone
    ApplyOptions options;
    options.guardSeq = _store->currentSeq();

    const quint64 requestId = addPending([completion](const Error &error) { completion(error, {}, {}); });
    list(requestId, *relPath, PropfindJob::Depth::One,
        [this, requestId, containerId, listing, options, completion](const Error &error, const RemoteItem &self, const QList<RemoteItem> &children) mutable {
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
            const auto result = applyListings(_store, _space, {listing}, options);
            if (!result.ok) {
                completion({ErrorCode::CannotSynchronize, tr("Could not store the folder listing"), {}}, {}, {});
                return;
            }
            if (result.skipped) {
                // the store has a newer view of the directory, or of rows in it, than this listing: serve that
                qCInfo(lcFpSpace) << "The listing of" << containerId << "is older than the store's; serving the store";
                if (result.changed) {
                    // what the listing could apply
                    signalWorkingSet();
                }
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

void SpaceBackend::fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion reply)
{
    const ItemCompletion completion = [this, id, reply = std::move(reply)](const Error &error, const Item &item) {
        QPointer<SpaceBackend> guard(this);
        reply(error, item);
        if (guard && error) {
            afterError(error, id);
        }
    };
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

// Writes (plan §4.5, §4.7)

const ExcludedFiles &SpaceBackend::excludes()
{
    if (!_excludes) {
        _excludes = ConflictPolicy::createDefaultExcludes();
    }
    return *_excludes;
}

StoredItem SpaceBackend::rowFrom(const RemoteItem &remote, const QString &parentId, const QString &name) const
{
    StoredItem row;
    row.id = remote.id;
    row.spaceId = _space.spaceId;
    row.parentId = parentId;
    row.name = remote.name.isEmpty() ? name : remote.name;
    row.isDir = remote.isDir;
    row.size = remote.size;
    row.mtime = remote.mtime;
    row.etag = remote.etag;
    row.checksum = remote.checksumHeader;
    row.perms = remote.perms.toString();
    row.shared = remote.shared;
    return row;
}

std::optional<StoredItem> SpaceBackend::storeRow(const StoredItem &row, bool *othersChanged)
{
    Q_ASSERT(!row.id.isEmpty() && row.parentId != rootContainerId());
    if (!_store->item(row.parentId)) {
        // the parent was deleted meanwhile (a scan stored it): a live row below it would be an orphan
        qCInfo(lcFpSpace) << "Not storing" << row.id << row.name << ": its parent" << row.parentId << "is gone";
        requestScan();
        return std::nullopt;
    }
    StoredItem stored = row;
    stored.spaceId = _space.spaceId;
    int tombstoned = 0;
    ItemStore::Transaction transaction(*_store);
    bool ok = true;
    // the server has this row under its name now: whatever the store has there is gone
    if (const auto other = _store->childByName(stored.parentId, stored.name); other && other->id != stored.id) {
        qCInfo(lcFpSpace) << "Replaced on the server:" << other->id << other->name << "by" << stored.id;
        tombstoned = _store->tombstoneSubtree(other->id);
        ok = tombstoned >= 0;
    }
    ok = ok && _store->upsert(stored) >= 0;
    ok = ok && transaction.commit();
    if (!ok) {
        qCWarning(lcFpSpace) << "Could not store" << stored.id << stored.name;
        return std::nullopt;
    }
    if (othersChanged) {
        *othersChanged = tombstoned > 0;
    }
    return _store->item(stored.id);
}

void SpaceBackend::addWrite(const WriteRef &write)
{
    write->requestId = addPending([write](const Error &error) { write->complete(error, {}, false); }, write->transferId);
}

void SpaceBackend::finishWrite(const WriteRef &write, const Error &error, const Item &item, bool shouldFetchContent)
{
    if (!takePending(write->requestId)) {
        // answered by stop(), leaving Online or cancelTransfer()
        return;
    }
    if (error) {
        qCInfo(lcFpSpace) << "Write" << write->transferId << "failed:" << static_cast<int>(error.code) << error.message;
    }
    const QString superseded = error || item.id.isEmpty() || item.id == write->supersededId ? QString() : write->supersededId;
    const auto taken = error || !write->taken || write->taken->id == item.id ? std::nullopt : write->taken;
    QPointer<SpaceBackend> guard(this);
    write->complete(error, item, shouldFetchContent);
    if (guard && error) {
        afterError(error, write->impliedMissingId);
    }
    // after the reply: the system has merged the item away by now
    if (guard && !superseded.isEmpty()) {
        announceAgain(superseded);
    }
    // after the reply: the system has the local item under its new name by now
    if (guard && taken) {
        revealTaken(*taken);
    }
}

void SpaceBackend::revealTaken(const StoredItem &taken)
{
    // listed again: what the write found is as old as its upload, and storing a row replaces whatever has its name
    const auto parentPath = _store->relativePath(taken.parentId);
    if (!parentPath || unavailable() || !_account) {
        requestScan();
        return;
    }
    const QString relPath = joinPath(*parentPath, taken.name);
    // aborted (stop(), leaving Online): a scan once possible brings it
    const quint64 requestId = addPending([this](const Error &) { requestScan(); });
    list(
        requestId, relPath, PropfindJob::Depth::Zero, [this, requestId, taken, relPath](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
            takePending(requestId);
            if (error || self.id != taken.id) {
                // gone or replaced since: a scan finds what is there now
                qCInfo(lcFpSpace) << "The server's" << taken.id << "is no longer at" << relPath << ": scanning";
                requestScan();
                return;
            }
            qCInfo(lcFpSpace) << "Announcing the server's" << self.id << relPath << ": the local item took another name";
            // a database error, or its folder is gone (then a scan was requested): the next scan brings it
            if (storeRow(rowFrom(self, taken.parentId, taken.name), nullptr)) {
                signalWorkingSet();
            }
        });
}

void SpaceBackend::announceAgain(const QString &id)
{
    const auto row = _store->item(id);
    if (!row || row->isDir) {
        return;
    }
    // the store has it live (the server has it there): a new change_seq brings it back to the system through the change feed
    qCInfo(lcFpSpace) << "Announcing" << id << row->name << "again: the system merged it into the reply of its edit, the server still has it";
    ItemStore::Transaction transaction(*_store);
    const bool ok = _store->tombstone(id) >= 0 && _store->upsert(*row) > 0;
    if (!ok || !transaction.commit()) {
        qCWarning(lcFpSpace) << "Could not announce" << id << "again";
        return;
    }
    signalWorkingSet();
}

StoredItem SpaceBackend::placedNow(const StoredItem &row)
{
    StoredItem placed = row;
    if (const auto current = _store->item(row.id)) {
        placed.parentId = current->parentId;
        placed.name = current->name;
    }
    return placed;
}

std::optional<QString> SpaceBackend::pathOfEdited(const WriteRef &write, const StoredItem &row)
{
    if (auto relPath = _store->relativePath(row.id)) {
        return relPath;
    }
    const auto folderIsThere = [this](const QString &id) { return _store->item(id) && _store->relativePath(id); };
    if (!_store->item(row.id) && !row.isDir) {
        // a scan tombstoned it while the edit was on its way (moved where nobody listed, or deleted), its folder is there:
        // as DomainController routes an edit of a tombstoned file
        StoredItem target = row;
        if (!folderIsThere(target.parentId) && !write->requestedParentId.isEmpty()) {
            // its stored folder is gone too (a scan moved it into a folder deleted since): the place the system has it at
            target.parentId = write->requestedParentId;
            target.name = write->requestedName;
        }
        if (folderIsThere(target.parentId)) {
            qCInfo(lcFpSpace) << row.id << row.name << "was tombstoned while its edit was on its way: saving the edit as one of a deleted file";
            onEditOfDeleted(write, target);
            return std::nullopt;
        }
    }
    finishWrite(write, noSuchItem(row.id));
    return std::nullopt;
}

void SpaceBackend::parentGone(const WriteRef &write, const QString &parentId)
{
    // deleted, or moved: a scan tells which; nothing is tombstoned here
    qCInfo(lcFpSpace) << "The parent" << parentId << "is gone from its place on the server";
    requestScan();
    if (_store->item(parentId)) {
        // still live here: the system must not delete it; it retries once the scan has caught up
        finishWrite(write, {ErrorCode::CannotSynchronize, tr("The folder changed on the server, please try again"), {}});
        return;
    }
    finishWrite(write, noSuchItem(parentId));
}

void SpaceBackend::runWrite(quint64 requestId, WriteVerb verb, const QString &relPath, const QString &argument, WriteDone done)
{
    if (!_account) {
        endPending(requestId, {ErrorCode::ServerUnreachable, tr("The account was deleted"), {}});
        return;
    }
    AbstractNetworkJob *job = nullptr;
    std::function<bool()> isParked;
    switch (verb) {
    case WriteVerb::MkCol: {
        auto mkcol = new Tracked<MkColJob>(_account, _space.davUrl, relPath, HeaderMap{}, nullptr);
        job = mkcol;
        isParked = [mkcol] { return mkcol->isParked(); };
        break;
    }
    case WriteVerb::Move: {
        // never over an existing item: the server answers 412 instead
        auto move =
            new Tracked<MoveJob>(_account, _space.davUrl, relPath, argument, HeaderMap{{QByteArrayLiteral("Overwrite"), QByteArrayLiteral("F")}}, nullptr);
        job = move;
        isParked = [move] { return move->isParked(); };
        break;
    }
    case WriteVerb::Delete: {
        auto remove = new Tracked<ConditionalDeleteJob>(_account, _space.davUrl, relPath, argument);
        job = remove;
        isParked = [remove] { return remove->isParked(); };
        break;
    }
    }

    auto request = new WriteJob(this);
    const auto it = _pending.find(requestId);
    Q_ASSERT(it != _pending.end());
    it->second.write = request;
    request->start(_account, job, std::move(isParked), [this, requestId, done = std::move(done)](const Error &error, const WriteReply &reply) {
        const auto it = _pending.find(requestId);
        if (it == _pending.end()) {
            // answered by stop()
            return;
        }
        it->second.write.clear();
        done(error, reply);
    });
}

void SpaceBackend::upload(
    const WriteRef &write, const QString &relPath, const QString &parentId, const std::optional<QString> &ifMatchEtag, bool createOnly, UploadDone done)
{
    // the write keeps its own descriptor: a conflict copy or a re-creation sends the content again
    const int fd = write->fd >= 0 ? ::dup(write->fd) : -1;
    if (fd < 0) {
        finishWrite(write, {ErrorCode::CannotSynchronize, tr("Could not read the file to upload"), {}});
        return;
    }
    const quint64 requestId = write->requestId;
    // the parent id makes it resumable: the same content to the same target continues the server's upload
    _transfers->upload(_account, _space.davUrl, relPath, parentId, fd, write->mtime, ifMatchEtag, createOnly, write->transferId,
        [this, requestId, done = std::move(done)](const Error &error, const TransferManager::UploadResult &result) {
            if (!_pending.count(requestId)) {
                // answered by stop()
                return;
            }
            done(error, result.fileId, Uploaded{result.etag, result.checksum});
        });
}

std::optional<bool> SpaceBackend::sameAsUploaded(const Uploaded &uploaded, const RemoteItem &server)
{
    if (!uploaded.etag.isEmpty()) {
        return server.etag == uploaded.etag;
    }
    // no etag (a TUS upload on oCIS): the checksum sent against the server's of the same type
    const auto sent = ChecksumHeader::parseChecksumHeader(uploaded.checksum);
    if (!sent.isValid()) {
        return std::nullopt;
    }
    for (const auto &entry : server.checksums.split(' ')) {
        const auto has = ChecksumHeader::parseChecksumHeader(entry.trimmed());
        if (has.isValid() && has.type() == sent.type()) {
            return has.checksum().compare(sent.checksum(), Qt::CaseInsensitive) == 0;
        }
    }
    return std::nullopt;
}

bool SpaceBackend::changedSinceUpload(const Uploaded &uploaded, const RemoteItem &server)
{
    // nothing to compare with: the system fetches what the server has, the bytes sent are on the server or in its history
    return !sameAsUploaded(uploaded, server).value_or(false);
}

void SpaceBackend::replyWithServerRow(const WriteRef &write, const QString &parentId, const QString &relPath, const QString &expectedId,
    const std::optional<Uploaded> &uploaded, const StoredItem &fallback)
{
    list(write->requestId, relPath, PropfindJob::Depth::Zero,
        [this, write, parentId, relPath, expectedId, uploaded, fallback](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
            if (error.code == ErrorCode::Cancelled) {
                finishWrite(write, error);
                return;
            }
            // a folder MKCOL created was empty: listed at the MKCOL's etag, so that a scan walks it once something is put in it, and
            // a recursive delete checks what others put in it. Without that etag, a mark no etag equals: walked by the next scan that
            // reaches it (the listing's etag may already include what another user put in it since)
            const auto markCreatedFolder = [this, &uploaded, &fallback](const StoredItem &stored) {
                const QString etag = fallback.etag.isEmpty() ? toBeListedAgain() : fallback.etag;
                if (!uploaded && stored.isDir && stored.id == fallback.id && stored.childrenEtag.isNull()) {
                    _store->setChildrenEtag(stored.id, etag);
                }
            };
            bool createConfirmed = false;
            if (!error && uploaded && write->isCreate && expectedId.isEmpty() && !self.isDir) {
                // a create the server didn't name (TUS on oCIS, a resumed upload that was complete): what has the name may be
                // another user's, put there since. Without a usable checksum, as classic discovery: equal size and mtime
                const bool ours = sameAsUploaded(*uploaded, self)
                                      .value_or(write->fd >= 0 && self.size == sizeOf(write->fd) && write->mtime > 0 && self.mtime == write->mtime);
                if (!ours) {
                    // ruling 6a: the local bytes go up under a conflict name, the other item is revealed once the system has that
                    qCInfo(lcFpSpace) << relPath << "has another item than was uploaded:" << self.id << ": the local file takes a conflict name";
                    write->taken = rowFrom(self, parentId, fallback.name);
                    createUnderConflictName(write, parentId, fallback.name, /*isDir=*/false, write->options);
                    return;
                }
                createConfirmed = true;
            }
            if (!error && (expectedId.isEmpty() || self.id == expectedId)) {
                bool othersChanged = false;
                const auto stored = storeRow(rowFrom(self, parentId, fallback.name), &othersChanged);
                if (!stored) {
                    finishWrite(write, storeFailed());
                    return;
                }
                markCreatedFolder(*stored);
                if (othersChanged) {
                    signalWorkingSet();
                }
                // changed again between the upload and the listing: the system fetches what the server has (ruling 13)
                const bool changedSince = uploaded && !createConfirmed && changedSinceUpload(*uploaded, self);
                if (changedSince) {
                    qCInfo(lcFpSpace) << relPath << "is not what was uploaded, or that can't be told: the system fetches the server's";
                }
                finishWrite(write, {}, toItem(*stored, writable()), changedSince);
                return;
            }
            if (error) {
                qCInfo(lcFpSpace) << "Could not list" << relPath << "after writing it:" << error.message << "; replying from the reply headers";
            } else {
                qCWarning(lcFpSpace) << "Found" << self.id << "at" << relPath << "instead of" << expectedId;
                requestScan();
            }
            if (fallback.id.isEmpty()) {
                // on the server, but unknown here: a retry finds it (create: the collision check adopts it)
                finishWrite(write, {ErrorCode::CannotSynchronize, tr("The server did not report the item's id"), {}});
                return;
            }
            bool othersChanged = false;
            const auto stored = storeRow(fallback, &othersChanged);
            if (!stored) {
                finishWrite(write, storeFailed());
                return;
            }
            markCreatedFolder(*stored);
            if (othersChanged) {
                signalWorkingSet();
            }
            finishWrite(write, {}, toItem(*stored, writable()));
        });
}

void SpaceBackend::checksumOfContents(const WriteRef &write, const QByteArray &serverChecksumHeader, std::function<void(const QByteArray &checksumHeader)> done)
{
    const auto type = ConflictPolicy::checksumTypeToCompare(serverChecksumHeader);
    // a duplicate for the thread, which closes it itself
    const int threadFd = (type != CheckSums::Algorithm::NONE && write->fd >= 0) ? ::dup(write->fd) : -1;
    if (threadFd < 0) {
        done({});
        return;
    }
    const quint64 requestId = write->requestId;
    auto promise = std::make_shared<QPromise<QByteArray>>();
    promise->start();
    auto watcher = new QFutureWatcher<QByteArray>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, requestId, done = std::move(done)] {
        watcher->deleteLater();
        if (!_pending.count(requestId)) {
            // answered meanwhile
            return;
        }
        const auto future = watcher->future();
        done(future.resultCount() > 0 ? future.result() : QByteArray());
    });
    // finished() is posted, never emitted from here
    watcher->setFuture(promise->future());
    QThreadPool::globalInstance()->start([promise, threadFd, type] {
        QByteArray header;
        QFile file;
        if (file.open(threadFd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
            if (file.seek(0)) {
                const QByteArray checksum = ComputeChecksum::computeNow(&file, type);
                if (!checksum.isEmpty()) {
                    header = ChecksumHeader(type, checksum).makeChecksumHeader();
                }
            }
            file.close();
        } else {
            ::close(threadFd);
        }
        promise->addResult(header);
        promise->finish();
    });
}

void SpaceBackend::createItem(const Item &itemTemplate, quint64 fields, int fd, quint64 options, const QString &transferId, WriteCompletion completion)
{
    auto write = std::make_shared<Write>();
    write->transferId = transferId;
    write->fd = fd;
    write->impliedMissingId = itemTemplate.parentId;
    write->isCreate = true;
    write->options = options;
    write->completion = std::move(completion);
    addWrite(write);
    if (!(fields & ItemField::Contents) || itemTemplate.isDir) {
        // only a file's contents are sent
        write->close();
    }
    write->mtime = itemTemplate.mtime > 0 ? itemTemplate.mtime : mtimeOf(write->fd);

    if (const auto error = writeUnavailable()) {
        finishWrite(write, error);
        return;
    }
    const auto parent = _store->item(itemTemplate.parentId);
    const auto parentPath = parent ? _store->relativePath(parent->id) : std::nullopt;
    if (!parent || !parentPath) {
        finishWrite(write, noSuchItem(itemTemplate.parentId));
        return;
    }
    if (!parent->isDir) {
        finishWrite(write, {ErrorCode::CannotSynchronize, tr("%1 is not a folder").arg(parent->name), {}});
        return;
    }
    const QString relPath = joinPath(*parentPath, itemTemplate.name);
    if (!isStorableName(itemTemplate.name) || ConflictPolicy::isExcludedName(excludes(), relPath, itemTemplate.isDir)) {
        // stays local (plan §4.5)
        qCInfo(lcFpSpace) << "Not synchronizing" << relPath << ": excluded";
        finishWrite(write, {ErrorCode::ExcludedFromSync, tr("%1 is not synchronized").arg(itemTemplate.name), {}});
        return;
    }
    qCInfo(lcFpSpace) << "Creating" << (itemTemplate.isDir ? "folder" : "file") << relPath << "in Space" << _space.spaceId;
    if (itemTemplate.isDir) {
        createDirectory(write, parent->id, relPath);
    } else {
        createFile(write, parent->id, relPath, itemTemplate.size, options);
    }
}

void SpaceBackend::createDirectory(const WriteRef &write, const QString &parentId, const QString &relPath)
{
    runWrite(write->requestId, WriteVerb::MkCol, relPath, QString(), [this, write, parentId, relPath](const Error &error, const WriteReply &reply) {
        if (!error) {
            StoredItem fallback;
            fallback.id = reply.fileId;
            fallback.parentId = parentId;
            fallback.name = lastSegment(relPath);
            fallback.isDir = true;
            fallback.etag = reply.etag;
            replyWithServerRow(write, parentId, relPath, reply.fileId, std::nullopt, fallback);
            return;
        }
        if (reply.httpStatus == 405) {
            // the name exists: what has it decides (two folders merge)
            list(write->requestId, relPath, PropfindJob::Depth::Zero,
                [this, write, parentId](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
                    if (error) {
                        finishWrite(write,
                            error.code == ErrorCode::NoSuchItem
                                ? Error{ErrorCode::CannotSynchronize, tr("The folder changed on the server, please try again"), {}}
                                : error);
                        return;
                    }
                    resolveCreateCollision(write, parentId, self, /*localIsDir=*/true, 0, 0);
                });
            return;
        }
        if (reply.httpStatus == 409 || error.code == ErrorCode::NoSuchItem) {
            parentGone(write, parentId);
            return;
        }
        finishWrite(write, error);
    });
}

void SpaceBackend::createFile(const WriteRef &write, const QString &parentId, const QString &relPath, qint64 templateSize, quint64 options)
{
    // a PUT would overwrite whatever has the name: look first
    list(write->requestId, relPath, PropfindJob::Depth::Zero,
        [this, write, parentId, relPath, templateSize, options](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
            if (!error) {
                resolveCreateCollision(write, parentId, self, /*localIsDir=*/false, write->fd >= 0 ? sizeOf(write->fd) : templateSize, options);
                return;
            }
            if (error.code != ErrorCode::NoSuchItem) {
                finishWrite(write, error);
                return;
            }
            if (write->fd < 0) {
                finishWithoutContents(write, relPath, options);
                return;
            }
            // never over a file created since the look (If-None-Match: *)
            upload(write, relPath, parentId, std::nullopt, /*createOnly=*/true,
                [this, write, parentId, relPath, templateSize, options](const Error &error, const QString &fileId, const Uploaded &uploaded) {
                    if (error.code == ErrorCode::VersionConflict) {
                        // the name was taken meanwhile: a collision after all, decided by the usual rules
                        if (++write->nameTakenRetries > MaxNameTakenRetries) {
                            finishWrite(
                                write, {ErrorCode::CannotSynchronize, tr("%1 keeps changing on the server, please try again").arg(lastSegment(relPath)), {}});
                            return;
                        }
                        qCInfo(lcFpSpace) << relPath << "was created on the server meanwhile";
                        createFile(write, parentId, relPath, templateSize, options);
                        return;
                    }
                    if (error.code == ErrorCode::NoSuchItem) {
                        parentGone(write, parentId);
                        return;
                    }
                    if (error) {
                        finishWrite(write, error);
                        return;
                    }
                    StoredItem fallback;
                    fallback.id = fileId;
                    fallback.parentId = parentId;
                    fallback.name = lastSegment(relPath);
                    fallback.size = sizeOf(write->fd);
                    fallback.mtime = write->mtime;
                    fallback.etag = uploaded.etag;
                    replyWithServerRow(write, parentId, relPath, fileId, uploaded, fallback);
                });
        });
}

void SpaceBackend::finishWithoutContents(const WriteRef &write, const QString &relPath, quint64 options)
{
    if (options & CreateOption::MayAlreadyExist) {
        // found by the system without contents, and the server has no file of that name: not matched
        qCInfo(lcFpSpace) << "No server item matches" << relPath;
        finishWrite(write, {}, Item{});
        return;
    }
    finishWrite(write, {ErrorCode::CannotSynchronize, tr("No contents were given for %1").arg(lastSegment(relPath)), {}});
}

void SpaceBackend::resolveCreateCollision(
    const WriteRef &write, const QString &parentId, const RemoteItem &server, bool localIsDir, qint64 localSize, quint64 options)
{
    const auto decide = [this, write, parentId, server, localIsDir, localSize, options](const QByteArray &localChecksum) {
        const auto action = ConflictPolicy::onCreateCollision(options, {localIsDir, localSize, localChecksum, localIsDir || write->fd >= 0, write->mtime},
            {server.isDir, server.size, server.checksumHeader, true, server.mtime});
        if (action == ConflictPolicy::CreateCollisionAction::UploadConflictCopy) {
            // a re-import whose local bytes may never have reached the server: they go up as a copy,
            // the server's file stays and is fetched (plan §4.7 row 1)
            qCInfo(lcFpSpace) << "Re-imported" << server.name << "differs from the server's" << server.id;
            uploadConflictCopy(write, parentId, server.name, server, QString());
            return;
        }
        if (action == ConflictPolicy::CreateCollisionAction::CreateUnderConflictName) {
            // never FilenameCollision: the system would rename the item it names, the server's (ruling 6a). The local item
            // takes another name; the server's is announced once the system has that
            qCInfo(lcFpSpace) << "Name collision with the server's" << server.id << server.name << ": the local item takes a conflict name";
            write->taken = rowFrom(server, parentId, server.name);
            createUnderConflictName(write, parentId, server.name, localIsDir, options);
            return;
        }
        // the server's item, known from now on: adopted
        bool othersChanged = false;
        const auto stored = storeRow(rowFrom(server, parentId, server.name), &othersChanged);
        if (!stored) {
            finishWrite(write, storeFailed());
            return;
        }
        if (othersChanged) {
            signalWorkingSet();
        }
        qCInfo(lcFpSpace) << "Adopting the server's" << stored->id << stored->name;
        finishWrite(write, {}, toItem(*stored, writable()));
    };
    const bool compareContent = !localIsDir && !server.isDir && write->fd >= 0 && localSize == server.size;
    if (!compareContent) {
        decide({});
        return;
    }
    checksumOfContents(write, server.checksumHeader, decide);
}

void SpaceBackend::createUnderConflictName(const WriteRef &write, const QString &parentId, const QString &name, bool isDir, quint64 options, int attempt)
{
    if (!isDir && write->fd < 0) {
        // no contents to create a file from
        const auto parentPath = _store->relativePath(parentId);
        finishWithoutContents(write, joinPath(parentPath.value_or(QString()), name), options);
        return;
    }
    const auto nextName = [this, write, parentId, name, isDir, options, attempt] {
        createUnderConflictName(write, parentId, name, isDir, options, attempt + 1);
    };
    lookAtConflictName(
        write, parentId, name, attempt,
        [this, write, parentId, name, isDir, nextName](const QString &copyName, const QString &copyPath) {
            qCInfo(lcFpSpace) << "Creating the local" << (isDir ? "folder" : "file") << name << "as" << copyName;
            if (isDir) {
                runWrite(write->requestId, WriteVerb::MkCol, copyPath, QString(),
                    [this, write, parentId, copyPath, copyName, nextName](const Error &error, const WriteReply &reply) {
                        if (!error) {
                            StoredItem fallback;
                            fallback.id = reply.fileId;
                            fallback.parentId = parentId;
                            fallback.name = copyName;
                            fallback.isDir = true;
                            fallback.etag = reply.etag;
                            replyWithServerRow(write, parentId, copyPath, reply.fileId, std::nullopt, fallback);
                            return;
                        }
                        if (reply.httpStatus == 405) {
                            // taken since the look
                            nextName();
                            return;
                        }
                        if (reply.httpStatus == 409 || error.code == ErrorCode::NoSuchItem) {
                            parentGone(write, parentId);
                            return;
                        }
                        finishWrite(write, error);
                    });
                return;
            }
            // never over what took the name since the look (If-None-Match: *, where the server honours it)
            upload(write, copyPath, parentId, std::nullopt, /*createOnly=*/true,
                [this, write, parentId, copyPath, copyName, nextName](const Error &error, const QString &fileId, const Uploaded &uploaded) {
                    if (error.code == ErrorCode::VersionConflict) {
                        nextName();
                        return;
                    }
                    if (error.code == ErrorCode::NoSuchItem) {
                        parentGone(write, parentId);
                        return;
                    }
                    if (error) {
                        finishWrite(write, error);
                        return;
                    }
                    StoredItem fallback;
                    fallback.id = fileId;
                    fallback.parentId = parentId;
                    fallback.name = copyName;
                    fallback.size = sizeOf(write->fd);
                    fallback.mtime = write->mtime;
                    fallback.etag = uploaded.etag;
                    replyWithServerRow(write, parentId, copyPath, fileId, uploaded, fallback);
                });
        },
        [this, write, parentId, isDir, nextName](const QString &copyName, const RemoteItem &existing) {
            if (isDir) {
                nextName();
                return;
            }
            hasContentsOf(write, existing, [this, write, parentId, copyName, existing, nextName](bool same) {
                if (!same) {
                    nextName();
                    return;
                }
                // an earlier attempt of this create uploaded it (its reply was lost): adopted, no second copy
                qCInfo(lcFpSpace) << "The server already has the local file as" << copyName << existing.id;
                bool othersChanged = false;
                const auto stored = storeRow(rowFrom(existing, parentId, copyName), &othersChanged);
                if (!stored) {
                    finishWrite(write, storeFailed());
                    return;
                }
                if (othersChanged) {
                    signalWorkingSet();
                }
                finishWrite(write, {}, toItem(*stored, writable()));
            });
        });
}

void SpaceBackend::lookAtConflictName(
    const WriteRef &write, const QString &parentId, const QString &name, int attempt, FreeConflictName free, TakenConflictName taken)
{
    if (attempt > MaxNameTakenRetries) {
        finishWrite(write, {ErrorCode::CannotSynchronize, tr("Could not find a free name for %1").arg(name), {}});
        return;
    }
    const auto parentPath = _store->relativePath(parentId);
    if (!parentPath) {
        finishWrite(write, noSuchItem(parentId));
        return;
    }
    // the classic client's pattern (plan §4.7 row 1), numbered from the second attempt on
    const QString copyName = numberedName(name, ConflictPolicy::conflictFileName(name, conflictTime(write->mtime)), attempt);
    const QString copyPath = joinPath(*parentPath, copyName);
    // a look first: a server that ignores If-None-Match (oCIS) would overwrite what has the name
    list(write->requestId, copyPath, PropfindJob::Depth::Zero,
        [this, write, copyName, copyPath, free = std::move(free), taken = std::move(taken)](
            const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
            if (error.code == ErrorCode::NoSuchItem) {
                free(copyName, copyPath);
                return;
            }
            if (error) {
                finishWrite(write, error);
                return;
            }
            taken(copyName, self);
        });
}

void SpaceBackend::hasContentsOf(const WriteRef &write, const RemoteItem &server, std::function<void(bool same)> done)
{
    const qint64 localSize = sizeOf(write->fd);
    if (server.isDir || write->fd < 0 || localSize != server.size) {
        done(false);
        return;
    }
    checksumOfContents(write, server.checksumHeader, [write, server, localSize, done = std::move(done)](const QByteArray &localChecksum) {
        // without a checksum to compare, as classic discovery: equal size and mtime
        const bool noChecksum = ConflictPolicy::checksumTypeToCompare(server.checksumHeader) == CheckSums::Algorithm::NONE;
        done(ConflictPolicy::sameContent(localSize, localChecksum, server.size, server.checksumHeader)
            || (noChecksum && write->mtime > 0 && write->mtime == server.mtime));
    });
}

void SpaceBackend::modifyItem(
    const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options, const QString &transferId, WriteCompletion completion)
{
    auto write = std::make_shared<Write>();
    write->transferId = transferId;
    write->fd = fd;
    write->baseContentVersion = baseVersion.contentVersion;
    write->options = options;
    write->requestedParentId = item.parentId;
    write->requestedName = item.name;
    write->impliedMissingId = (changedFields & ItemField::ParentItemIdentifier) ? item.parentId : item.id;
    write->supersededId = item.id;
    write->completion = std::move(completion);
    addWrite(write);
    if (!(changedFields & ItemField::Contents)) {
        write->close();
    }
    write->mtime = item.mtime > 0 ? item.mtime : mtimeOf(write->fd);

    if (const auto error = writeUnavailable()) {
        finishWrite(write, error);
        return;
    }
    const auto row = _store->item(item.id);
    if (!row && write->fd >= 0) {
        // tombstoned (e.g. moved on the server into a folder nobody listed, which looks like a deletion): the edit is
        // saved as one of a deleted file, at the place the system has the item, as long as that folder is there
        const auto deleted = _store->item(item.id, /*includeDeleted=*/true);
        if (deleted && !deleted->isDir && deleted->spaceId == _space.spaceId && deleted->parentId != rootContainerId()) {
            StoredItem target = *deleted;
            if (changedFields & ItemField::ParentItemIdentifier) {
                target.parentId = item.parentId;
            }
            if (changedFields & ItemField::Filename) {
                target.name = item.name;
            }
            if (!(changedFields & ItemField::ParentItemIdentifier) && !_store->item(target.parentId)) {
                // the stored folder is gone (a scan moved the item into a folder deleted since): the place the system has it at,
                // as DomainController routes it
                target.parentId = item.parentId;
                target.name = item.name;
            }
            const auto parent = _store->item(target.parentId);
            if (parent && parent->isDir && parent->spaceId == _space.spaceId && _store->relativePath(target.parentId)) {
                if (!isStorableName(target.name)) {
                    finishWrite(write, {ErrorCode::CannotSynchronize, tr("The server can't store the name %1").arg(target.name), {}});
                    return;
                }
                qCInfo(lcFpSpace) << "Modifying" << item.id << target.name << "which is deleted here: saving the edit as a new file";
                onEditOfDeleted(write, target);
                return;
            }
        }
    }
    if (!row || !_store->relativePath(item.id)) {
        finishWrite(write, noSuchItem(item.id));
        return;
    }
    const QString newParentId = (changedFields & ItemField::ParentItemIdentifier) ? item.parentId : row->parentId;
    const QString newName = (changedFields & ItemField::Filename) ? item.name : row->name;
    const bool moves = newParentId != row->parentId || newName != row->name;
    const bool uploads = write->fd >= 0;
    if (moves && row->parentId == rootContainerId()) {
        finishWrite(write, {ErrorCode::NotPermitted, tr("The folder of a Space can't be renamed or moved"), {}});
        return;
    }
    if (uploads && row->isDir) {
        finishWrite(write, {ErrorCode::CannotSynchronize, tr("%1 is a folder").arg(row->name), {}});
        return;
    }
    if ((changedFields & ItemField::Contents) && !row->isDir && !uploads) {
        // a content change without the content: nothing to send, and the old item is not the result
        finishWrite(write, {ErrorCode::CannotSynchronize, tr("No contents were given for %1").arg(row->name), {}});
        return;
    }
    // what the server's content is compared with: the system's base version, else the stored one
    // (when the store has an etag to trust)
    const QByteArray reference = !baseVersion.contentVersion.isEmpty() ? baseVersion.contentVersion
        : row->etag.isEmpty()                                          ? QByteArray()
                                                                       : versionOf(*row).contentVersion;
    // accepted locally, sent with the next upload (X-OC-Mtime): the client has no PROPPATCH
    const bool storesMtime = (changedFields & ItemField::ContentModificationDate) && !uploads && !row->isDir && item.mtime > 0;
    qCInfo(lcFpSpace) << "Modifying" << row->id << row->name << "fields" << changedFields << (moves ? "moving" : "") << (uploads ? "uploading" : "");

    const auto afterMove = [this, write, reference, storesMtime, options, uploads, mtime = item.mtime](const StoredItem &current) {
        if (uploads) {
            // the server's content (as stored, or as the move found it) is not what the local edit
            // started from: a conflict, whatever If-Match would say. No etag: uploadEdit() asks first.
            const bool conflict = !reference.isEmpty() && !current.etag.isEmpty() && versionOf(current).contentVersion != reference;
            uploadEdit(write, current, conflict, options);
            return;
        }
        std::optional<StoredItem> result = current;
        if (storesMtime && current.mtime != mtime) {
            StoredItem changed = current;
            changed.mtime = mtime;
            result = _store->upsert(changed) >= 0 ? _store->item(current.id) : std::nullopt;
        }
        if (!result) {
            finishWrite(write, storeFailed());
            return;
        }
        // the other fields are accepted and discarded (remainingFields is always 0)
        finishWrite(write, {}, toItem(*result, writable()));
    };
    if (!moves) {
        afterMove(*row);
        return;
    }
    if (newParentId != row->parentId) {
        const auto parent = _store->item(newParentId);
        if (!parent || !parent->isDir || parent->spaceId != _space.spaceId) {
            finishWrite(write, noSuchItem(newParentId));
            return;
        }
    }
    if (!isStorableName(newName)) {
        finishWrite(write, {ErrorCode::CannotSynchronize, tr("The server can't store the name %1").arg(newName), {}});
        return;
    }
    moveItem(write, *row, newParentId, newName, afterMove);
}

void SpaceBackend::moveItem(
    const WriteRef &write, const StoredItem &row, const QString &newParentId, const QString &newName, std::function<void(const StoredItem &moved)> next)
{
    const auto sourcePath = _store->relativePath(row.id);
    const auto parentPath = _store->relativePath(newParentId);
    if (!sourcePath || !parentPath) {
        finishWrite(write, noSuchItem(sourcePath ? newParentId : row.id));
        return;
    }
    const QString source = *sourcePath;
    // the item must still be where the store has it: a stale store would move someone else's
    list(write->requestId, source, PropfindJob::Depth::Zero,
        [this, write, row, newParentId, newName, source, targetPath = joinPath(*parentPath, newName), next](
            const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
            if (error.code == ErrorCode::NoSuchItem) {
                // not there: maybe moved already (an earlier MOVE whose reply was lost)
                findMoved(write, row, newParentId, newName, targetPath, next);
                return;
            }
            if (error) {
                finishWrite(write, error);
                return;
            }
            if (self.id != row.id) {
                qCWarning(lcFpSpace) << "Found" << self.id << "at the place of" << row.id << ": not moving it";
                requestScan();
                finishWrite(write, {ErrorCode::CannotSynchronize, tr("%1 changed on the server, please try again").arg(row.name), {}});
                return;
            }
            sendMove(write, row, source, newParentId, newName, 0, next);
        });
}

void SpaceBackend::sendMove(const WriteRef &write, const StoredItem &row, const QString &source, const QString &newParentId, const QString &newName,
    int attempt, const std::function<void(const StoredItem &moved)> &next)
{
    if (attempt == 0) {
        moveTo(write, row, source, newParentId, newName, next, [this, write, row, source, newParentId, newName, next](const QString &targetPath) {
            // Overwrite: F, and something has the name: the item itself (moved before), or another
            list(write->requestId, targetPath, PropfindJob::Depth::Zero,
                [this, write, row, source, newParentId, newName, next](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
                    if (error.code == ErrorCode::NoSuchItem) {
                        // taken a moment ago, free now: the system tries again
                        requestScan();
                        finishWrite(write, {ErrorCode::CannotSynchronize, tr("%1 changed on the server, please try again").arg(newName), {}});
                        return;
                    }
                    if (error) {
                        finishWrite(write, error);
                        return;
                    }
                    if (self.id == row.id) {
                        storeMoved(write, self, newParentId, newName, next);
                        return;
                    }
                    // never FilenameCollision: the system would rename the item it names, the server's (ruling 6a). This
                    // item takes a conflict name; the server's is announced once the system has that
                    qCInfo(lcFpSpace) << newName << "is taken on the server by" << self.id << ": moving" << row.id << "to a conflict name";
                    write->taken = rowFrom(self, newParentId, newName);
                    sendMove(write, row, source, newParentId, newName, 1, next);
                });
        });
        return;
    }
    // attempts 1...: the conflict names of newName, each looked at first
    const auto nextName = [this, write, row, source, newParentId, newName, attempt, next] {
        sendMove(write, row, source, newParentId, newName, attempt + 1, next);
    };
    lookAtConflictName(
        write, newParentId, newName, attempt - 1,
        [this, write, row, source, newParentId, next, nextName](const QString &copyName, const QString &) {
            moveTo(write, row, source, newParentId, copyName, next, [nextName](const QString &) {
                // taken since the look
                nextName();
            });
        },
        [this, write, row, newParentId, next, nextName](const QString &copyName, const RemoteItem &existing) {
            if (existing.id == row.id) {
                // there already: an earlier attempt of this rename moved it to this conflict name
                storeMoved(write, existing, newParentId, copyName, next);
                return;
            }
            nextName();
        });
}

void SpaceBackend::moveTo(const WriteRef &write, const StoredItem &row, const QString &source, const QString &newParentId, const QString &targetName,
    const std::function<void(const StoredItem &moved)> &next, const std::function<void(const QString &targetPath)> &taken)
{
    const auto parentPath = _store->relativePath(newParentId);
    if (!parentPath) {
        finishWrite(write, noSuchItem(newParentId));
        return;
    }
    const QString targetPath = joinPath(*parentPath, targetName);
    // MoveJob wants the destination as a full URL path (propagateremotemove.cpp)
    const QString destination = QDir::cleanPath(_space.davUrl.path() + QLatin1Char('/') + targetPath);
    runWrite(write->requestId, WriteVerb::Move, source, destination,
        [this, write, row, newParentId, targetName, targetPath, next, taken](const Error &error, const WriteReply &reply) {
            if (error) {
                if (reply.httpStatus == 412) {
                    // never over an existing item (Overwrite: F)
                    taken(targetPath);
                    return;
                }
                if (reply.httpStatus == 409) {
                    // the new parent is not there
                    parentGone(write, newParentId);
                    return;
                }
                if (error.code == ErrorCode::NoSuchItem) {
                    findMoved(write, row, newParentId, targetName, targetPath, next);
                    return;
                }
                finishWrite(write, error);
                return;
            }
            // the item at its new place, as the server has it
            list(write->requestId, targetPath, PropfindJob::Depth::Zero,
                [this, write, row, newParentId, targetName, next](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
                    if (error.code == ErrorCode::Cancelled) {
                        finishWrite(write, error);
                        return;
                    }
                    if (!error && self.id != row.id) {
                        // moved, but something else is there now: no success to report
                        qCWarning(lcFpSpace) << "Found" << self.id << "where" << row.id << "was moved to";
                        requestScan();
                        finishWrite(write, {ErrorCode::CannotSynchronize, tr("%1 changed on the server, please try again").arg(targetName), {}});
                        return;
                    }
                    if (!error) {
                        storeMoved(write, self, newParentId, targetName, next);
                        return;
                    }
                    // the MOVE succeeded; the listing didn't: the row moves as asked
                    StoredItem moved = row;
                    moved.parentId = newParentId;
                    moved.name = targetName;
                    bool othersChanged = false;
                    const auto stored = storeRow(moved, &othersChanged);
                    if (!stored) {
                        finishWrite(write, storeFailed());
                        return;
                    }
                    if (othersChanged) {
                        signalWorkingSet();
                    }
                    next(*stored);
                });
        });
}

void SpaceBackend::findMoved(const WriteRef &write, const StoredItem &row, const QString &newParentId, const QString &newName, const QString &targetPath,
    const std::function<void(const StoredItem &moved)> &next)
{
    list(write->requestId, targetPath, PropfindJob::Depth::Zero,
        [this, write, row, newParentId, newName, next](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
            if (error.code == ErrorCode::Cancelled) {
                finishWrite(write, error);
                return;
            }
            if (!error && self.id == row.id) {
                // where it was to go: done
                qCInfo(lcFpSpace) << row.id << "is at its new place already";
                storeMoved(write, self, newParentId, newName, next);
                return;
            }
            // deleted or moved elsewhere on the server: a scan tells; only a tombstone makes it NoSuchItem
            requestScan();
            finishWrite(write, {ErrorCode::CannotSynchronize, tr("%1 changed on the server, please try again").arg(row.name), {}});
        });
}

void SpaceBackend::storeMoved(
    const WriteRef &write, const RemoteItem &self, const QString &newParentId, const QString &newName, const std::function<void(const StoredItem &moved)> &next)
{
    bool othersChanged = false;
    const auto stored = storeRow(rowFrom(self, newParentId, newName), &othersChanged);
    if (!stored) {
        finishWrite(write, storeFailed());
        return;
    }
    if (othersChanged) {
        signalWorkingSet();
    }
    next(*stored);
}

void SpaceBackend::uploadEdit(const WriteRef &write, const StoredItem &edited, bool knownConflict, quint64 options)
{
    if (knownConflict) {
        qCInfo(lcFpSpace) << "The edit of" << edited.id << edited.name << "is based on another version than the server's";
        onEditConflict(write, edited, options);
        return;
    }
    const auto relPath = pathOfEdited(write, edited);
    if (!relPath) {
        return;
    }
    // what is listed and uploaded is at relPath, where the store has the item now
    const StoredItem row = placedNow(edited);
    if (row.etag.isEmpty()) {
        // no etag for If-Match (an unconditional PUT could overwrite anything): the server's item decides
        list(write->requestId, *relPath, PropfindJob::Depth::Zero,
            [this, write, row, options](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
                if (error.code == ErrorCode::NoSuchItem) {
                    onEditOfDeleted(write, row);
                    return;
                }
                if (error) {
                    finishWrite(write, error);
                    return;
                }
                if (self.id != row.id) {
                    // another item at its place: the local content goes up as a copy next to it
                    uploadConflictCopy(write, row.parentId, row.name, self, row.id);
                    return;
                }
                const auto stored = storeRow(rowFrom(self, row.parentId, row.name), nullptr);
                if (!stored) {
                    finishWrite(write, storeFailed());
                    return;
                }
                if (stored->etag.isEmpty()) {
                    finishWrite(write, {ErrorCode::CannotSynchronize, tr("The server did not report a version of %1").arg(row.name), {}});
                    return;
                }
                const QByteArray &base = write->baseContentVersion;
                uploadEdit(write, *stored, !base.isEmpty() && base != versionOf(*stored).contentVersion, options);
            });
        return;
    }
    upload(write, *relPath, row.parentId, row.etag, /*createOnly=*/false,
        [this, write, row, options, path = *relPath](const Error &error, const QString &, const Uploaded &uploaded) {
            if (error.code == ErrorCode::VersionConflict) {
                onEditConflict(write, row, options);
                return;
            }
            if (error.code == ErrorCode::NoSuchItem) {
                onEditOfDeleted(write, row);
                return;
            }
            if (error) {
                finishWrite(write, error);
                return;
            }
            StoredItem fallback = row;
            fallback.etag = uploaded.etag;
            fallback.size = sizeOf(write->fd);
            fallback.mtime = write->mtime;
            fallback.checksum.clear();
            replyWithServerRow(write, row.parentId, path, row.id, uploaded, fallback);
        });
}

void SpaceBackend::onEditConflict(const WriteRef &write, const StoredItem &edited, quint64 options)
{
    const auto relPath = pathOfEdited(write, edited);
    if (!relPath) {
        return;
    }
    // what is listed is at relPath, where the store has the item now
    const StoredItem row = placedNow(edited);
    // what the server has at the item's path now: the original, or what replaced it
    list(write->requestId, *relPath, PropfindJob::Depth::Zero,
        [this, write, row, options](const Error &error, const RemoteItem &server, const QList<RemoteItem> &) {
            if (error.code == ErrorCode::NoSuchItem) {
                // If-Match fails on a missing item too (plan §4.7 row 5)
                onEditOfDeleted(write, row);
                return;
            }
            if (error) {
                finishWrite(write, error);
                return;
            }
            const qint64 localSize = sizeOf(write->fd);
            const auto resolve = [this, write, row, options, server, localSize](const QByteArray &localChecksum) {
                if (!server.isDir && ConflictPolicy::sameContent(localSize, localChecksum, server.size, server.checksumHeader)) {
                    // the server has this content already (e.g. a retried upload): nothing conflicts
                    qCInfo(lcFpSpace) << "The server already has the edit of" << row.id << row.name;
                    bool othersChanged = false;
                    const auto stored = storeRow(rowFrom(server, row.parentId, row.name), &othersChanged);
                    if (!stored) {
                        finishWrite(write, storeFailed());
                        return;
                    }
                    if (othersChanged) {
                        signalWorkingSet();
                    }
                    finishWrite(write, {}, toItem(*stored, writable()));
                    return;
                }
                if (ConflictPolicy::onEditVersionConflict(options) == ConflictPolicy::EditConflictAction::FailWithVersionConflict) {
                    qCInfo(lcFpSpace) << "Version conflict on" << row.id << row.name << ": the system resolves it";
                    finishWrite(write, {ErrorCode::VersionConflict, tr("%1 was changed on the server").arg(row.name), {}});
                    return;
                }
                uploadConflictCopy(write, row.parentId, row.name, server, row.id);
            };
            if (server.isDir || localSize != server.size) {
                resolve({});
                return;
            }
            checksumOfContents(write, server.checksumHeader, resolve);
        });
}

void SpaceBackend::uploadConflictCopy(
    const WriteRef &write, const QString &parentId, const QString &name, const RemoteItem &server, const QString &originalId, int attempt)
{
    // the copy is on the server: stored, the server's item at name too, and that is the reply
    const auto copied = [this, write, parentId, name, server, originalId](const StoredItem &copyRow) {
        if (!copyRow.id.isEmpty() && !storeRow(copyRow, nullptr)) {
            finishWrite(write, storeFailed());
            return;
        }
        // the reply: the server's item at the original's path, whose content the system fetches
        const auto stored = storeRow(rowFrom(server, parentId, name), nullptr);
        if (!stored) {
            finishWrite(write, storeFailed());
            return;
        }
        signalWorkingSet();
        if (stored->isDir) {
            // a folder took the file's place: the file is gone, its content is in the copy
            finishWrite(write, noSuchItem(originalId));
            return;
        }
        // another id there (modifyItem): the system merges the item into it
        finishWrite(write, {}, toItem(*stored, writable()), /*shouldFetchContent=*/true);
    };
    const auto nextName = [this, write, parentId, name, server, originalId, attempt] {
        uploadConflictCopy(write, parentId, name, server, originalId, attempt + 1);
    };
    lookAtConflictName(
        write, parentId, name, attempt,
        [this, write, parentId, name, server, copied, nextName](const QString &copyName, const QString &copyPath) {
            qCInfo(lcFpSpace) << "Conflict on" << name << ": the local version goes to the server as" << copyName;
            // never over another copy that came since the look (If-None-Match: *, where the server honours it)
            upload(write, copyPath, parentId, std::nullopt, /*createOnly=*/true,
                [this, write, parentId, server, copyPath, copyName, copied, nextName](const Error &error, const QString &fileId, const Uploaded &uploaded) {
                    if (error.code == ErrorCode::VersionConflict) {
                        // the name is taken (another copy of the same second): the next one
                        nextName();
                        return;
                    }
                    if (error.code == ErrorCode::NoSuchItem) {
                        parentGone(write, parentId);
                        return;
                    }
                    if (error) {
                        finishWrite(write, error);
                        return;
                    }
                    // the copy, as the server has it: the system learns it through the working set
                    list(write->requestId, copyPath, PropfindJob::Depth::Zero,
                        [this, write, parentId, server, copyName, etag = uploaded.etag, fileId, copied](
                            const Error &error, const RemoteItem &copy, const QList<RemoteItem> &) {
                            if (error.code == ErrorCode::Cancelled) {
                                finishWrite(write, error);
                                return;
                            }
                            if (!error) {
                                copied(rowFrom(copy, parentId, copyName));
                                return;
                            }
                            // from the PUT's headers; empty id: the next scan brings it
                            StoredItem copyRow;
                            copyRow.id = fileId;
                            copyRow.parentId = parentId;
                            copyRow.name = copyName;
                            copyRow.size = sizeOf(write->fd);
                            copyRow.mtime = write->mtime;
                            copyRow.etag = etag;
                            copyRow.perms = server.perms.toString();
                            copied(copyRow);
                        });
                });
        },
        [this, write, parentId, copied, nextName](const QString &copyName, const RemoteItem &existing) {
            hasContentsOf(write, existing, [parentId, copyName, existing, copied, nextName, this](bool same) {
                if (!same) {
                    nextName();
                    return;
                }
                // an earlier attempt of this edit uploaded it (its reply was lost): no second copy
                qCInfo(lcFpSpace) << "The server already has the local version as" << copyName << existing.id;
                copied(rowFrom(existing, parentId, copyName));
            });
        });
}

void SpaceBackend::onEditOfDeleted(const WriteRef &write, const StoredItem &row)
{
    write->supersededId = row.id;
    const auto parentPath = _store->relativePath(row.parentId);
    if (!parentPath) {
        finishWrite(write, noSuchItem(row.parentId));
        return;
    }
    // is the parent still where the store has it?
    list(write->requestId, *parentPath, PropfindJob::Depth::Zero,
        [this, write, row, parentPath = *parentPath](const Error &error, const RemoteItem &parent, const QList<RemoteItem> &) {
            if (error && error.code != ErrorCode::NoSuchItem) {
                finishWrite(write, error);
                return;
            }
            const bool parentExists = !error && parent.id == row.parentId;
            if (ConflictPolicy::onEditOfRemotelyDeleted(parentExists) == ConflictPolicy::EditOfDeletedAction::FailWithNoSuchItem) {
                parentGone(write, row.parentId);
                return;
            }
            // what is at the item's path now: an upload must not overwrite it
            const QString relPath = joinPath(parentPath, row.name);
            list(write->requestId, relPath, PropfindJob::Depth::Zero,
                [this, write, row, relPath](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
                    if (error && error.code != ErrorCode::NoSuchItem) {
                        finishWrite(write, error);
                        return;
                    }
                    if (!error && self.id == row.id) {
                        // there after all (e.g. back from a renamed parent): the edit again, conditional on what it is now
                        if (write->editRetried) {
                            requestScan();
                            finishWrite(write, {ErrorCode::CannotSynchronize, tr("%1 changed on the server, please try again").arg(row.name), {}});
                            return;
                        }
                        write->editRetried = true;
                        const auto stored = storeRow(rowFrom(self, row.parentId, row.name), nullptr);
                        if (!stored) {
                            finishWrite(write, storeFailed());
                            return;
                        }
                        const QByteArray &base = write->baseContentVersion;
                        uploadEdit(write, *stored, !base.isEmpty() && base != versionOf(*stored).contentVersion, write->options);
                        return;
                    }
                    if (!error) {
                        // another item has the name now: this edit's own upload by an earlier attempt (its reply lost), else the
                        // local content goes up as a copy next to it
                        adoptOrCopyAfterEditOfDeleted(write, row, self);
                        return;
                    }
                    // deleted on the server while edited here: the edit comes back as a new file (plan §4.7 row 5)
                    qCInfo(lcFpSpace) << row.id << row.name << "was deleted on the server: uploading the edit as a new file";
                    // never over what may have come meanwhile (If-None-Match: *)
                    upload(write, relPath, row.parentId, std::nullopt, /*createOnly=*/true,
                        [this, write, row, relPath](const Error &error, const QString &fileId, const Uploaded &uploaded) {
                            if (error.code == ErrorCode::VersionConflict) {
                                // something has the name now: look again (the same item, or another one for a copy)
                                if (++write->nameTakenRetries > MaxNameTakenRetries) {
                                    finishWrite(
                                        write, {ErrorCode::CannotSynchronize, tr("%1 keeps changing on the server, please try again").arg(row.name), {}});
                                    return;
                                }
                                onEditOfDeleted(write, row);
                                return;
                            }
                            if (error.code == ErrorCode::NoSuchItem) {
                                parentGone(write, row.parentId);
                                return;
                            }
                            if (error) {
                                finishWrite(write, error);
                                return;
                            }
                            // the old id is gone from this place for good; the reply carries the new one, into which the system merges
                            // the item. Unless a listing meanwhile found the old id elsewhere (moved, not deleted): that row stays.
                            const auto current = _store->item(row.id);
                            if (current && current->parentId == row.parentId && current->name == row.name && _store->tombstoneSubtree(row.id) > 0) {
                                signalWorkingSet();
                            }
                            StoredItem fallback;
                            fallback.id = fileId;
                            fallback.parentId = row.parentId;
                            fallback.name = row.name;
                            fallback.size = sizeOf(write->fd);
                            fallback.mtime = write->mtime;
                            fallback.etag = uploaded.etag;
                            fallback.perms = row.perms;
                            replyWithServerRow(write, row.parentId, relPath, fileId, uploaded, fallback);
                        });
                });
        });
}

void SpaceBackend::adoptOrCopyAfterEditOfDeleted(const WriteRef &write, const StoredItem &row, const RemoteItem &server)
{
    // as for an edit conflict (a retried upload)
    hasContentsOf(write, server, [this, write, row, server](bool same) {
        if (!same) {
            uploadConflictCopy(write, row.parentId, row.name, server, row.id);
            return;
        }
        qCInfo(lcFpSpace) << "The server already has the edit of" << row.id << row.name << "as" << server.id;
        // storing it tombstones a stale live row of the old id at that name
        bool othersChanged = false;
        const auto stored = storeRow(rowFrom(server, row.parentId, row.name), &othersChanged);
        if (!stored) {
            finishWrite(write, storeFailed());
            return;
        }
        if (othersChanged) {
            signalWorkingSet();
        }
        // another id: the system merges the item into it
        finishWrite(write, {}, toItem(*stored, writable()));
    });
}

void SpaceBackend::deleteItem(const QString &id, const ItemVersion &baseVersion, quint64 options, ErrorCompletion completion)
{
    const quint64 requestId = addPending([this, id, completion](const Error &error) {
        QPointer<SpaceBackend> guard(this);
        completion(error);
        if (guard && error) {
            afterError(error, id);
        }
    });
    if (const auto error = writeUnavailable()) {
        endPending(requestId, error);
        return;
    }
    const auto row = _store->item(id);
    const auto relPath = row ? _store->relativePath(id) : std::nullopt;
    if (!row || !relPath) {
        endPending(requestId, noSuchItem(id));
        return;
    }
    if (row->parentId == rootContainerId()) {
        endPending(requestId, {ErrorCode::NotPermitted, tr("The folder of a Space can't be deleted"), {}});
        return;
    }
    qCInfo(lcFpSpace) << "Deleting" << row->id << row->name << "options" << options;
    if (!row->isDir) {
        if (row->etag.isEmpty()) {
            // nothing to make the DELETE conditional with: ask the server first
            recheckDelete(requestId, *row, baseVersion, false);
            return;
        }
        if (ConflictPolicy::onDelete(false, baseVersion.contentVersion, versionOf(*row).contentVersion) == ConflictPolicy::DeleteAction::RejectDeletion) {
            // changed on the server since the system's version: it comes back (plan §4.7 row 4)
            qCInfo(lcFpSpace) << "Not deleting" << row->id << row->name << ": changed on the server";
            endPending(requestId, {ErrorCode::DeletionRejected, tr("%1 was changed on the server").arg(row->name), toItem(*row, writable())});
            return;
        }
        sendDelete(requestId, *row, row->etag, baseVersion, false);
        return;
    }
    if (options & DeleteOption::Recursive) {
        // the folder the store knows, unchanged since: a stale store must not delete what is new on the server
        list(requestId, *relPath, PropfindJob::Depth::Zero,
            [this, requestId, row = *row, baseVersion](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
                if (error.code == ErrorCode::NoSuchItem) {
                    onDeleteNotFound(requestId, row);
                    return;
                }
                if (error) {
                    endPending(requestId, error);
                    return;
                }
                if (self.id != row.id) {
                    // the path names another item now: not the folder to delete
                    requestScan();
                    endPending(requestId, {ErrorCode::CannotSynchronize, tr("%1 changed on the server, please try again").arg(row.name), {}});
                    return;
                }
                // the etag a scan stores for a folder says nothing of what is in it: only a folder listed at this very
                // etag, with every folder below it listed, has nothing in it the system was not given
                if (row.childrenEtag.isNull() || row.childrenEtag != self.etag || !subtreeListed(row.id)) {
                    // something changed inside since it was listed (maybe only by our own writes), or it never was: everything
                    // in it must be known to the system as the server has it
                    auto walk = std::make_shared<DeleteWalk>();
                    walk->folder = row;
                    walk->baseVersion = baseVersion;
                    walk->queue.append({_store->relativePath(row.id).value_or(QString()), row.id});
                    walkBeforeDelete(requestId, walk);
                    return;
                }
                // what is in it goes with it, as in the classic client; nothing may change in it meanwhile
                sendDelete(requestId, row, self.etag, baseVersion, false);
            });
        return;
    }
    if (!_store->children(id, {}, 1).isEmpty()) {
        endPending(requestId, {ErrorCode::DirectoryNotEmpty, tr("%1 is not empty").arg(row->name), {}});
        return;
    }
    // the system may not know what the server has in it
    list(requestId, *relPath, PropfindJob::Depth::One,
        [this, requestId, row = *row, baseVersion](const Error &error, const RemoteItem &self, const QList<RemoteItem> &children) {
            if (error.code == ErrorCode::NoSuchItem) {
                onDeleteNotFound(requestId, row);
                return;
            }
            if (error) {
                endPending(requestId, error);
                return;
            }
            if (self.id != row.id) {
                // the path names another item now: not the folder to delete
                requestScan();
                endPending(requestId, {ErrorCode::CannotSynchronize, tr("%1 changed on the server, please try again").arg(row.name), {}});
                return;
            }
            if (!children.isEmpty()) {
                endPending(requestId, {ErrorCode::DirectoryNotEmpty, tr("%1 is not empty").arg(row.name), {}});
                return;
            }
            sendDelete(requestId, row, self.etag, baseVersion, false);
        });
}

void SpaceBackend::setDeleteWalkLimits(int maxFolders, int maxEntries)
{
    _maxDeleteWalkFolders = std::max(1, maxFolders);
    _maxDeleteWalkEntries = std::max(0, maxEntries);
}

bool SpaceBackend::subtreeListed(const QString &id)
{
    QStringList folders{id};
    while (!folders.isEmpty()) {
        const QString current = folders.takeLast();
        for (const auto &child : _store->children(current, {}, -1)) {
            if (!child.isDir) {
                continue;
            }
            if (child.childrenEtag.isNull()) {
                return false;
            }
            folders.append(child.id);
        }
    }
    return true;
}

void SpaceBackend::rejectDelete(quint64 requestId, const StoredItem &folder, const QString &reason)
{
    qCInfo(lcFpSpace) << "Not deleting" << folder.id << folder.name << ":" << reason;
    // the user sees what is there now before deleting it
    requestScan();
    // the folder as the store has it now (a scan may have renamed or moved it meanwhile)
    const auto current = _store->item(folder.id);
    if (!current) {
        // gone from the server meanwhile, as the store learned: what was asked
        endPending(requestId, noSuchItem(folder.id));
        return;
    }
    endPending(requestId, {ErrorCode::DeletionRejected, tr("%1 was changed on the server").arg(current->name), toItem(*current, writable())});
}

bool SpaceBackend::neverOpened(const QString &id)
{
    const auto row = _store->item(id);
    return !row || (row->isDir && row->childrenEtag.isNull() && !row->materialized);
}

void SpaceBackend::walkBeforeDelete(quint64 requestId, const std::shared_ptr<DeleteWalk> &walk)
{
    // "known to the system" is "stored" here; that the system was given every stored row in the folder is DomainController's
    // check before it routes the delete (the anchor check). A folder never opened has nothing in it the system was given:
    // what the server has there goes with it, as when the user deletes a folder in the classic client
    if (walk->queue.isEmpty()) {
        qCInfo(lcFpSpace) << "Everything in" << walk->folder.id << walk->folder.name << "is known: deleting it";
        sendDelete(requestId, walk->folder, walk->folderEtag, walk->baseVersion, false);
        return;
    }
    if (walk->folders >= _maxDeleteWalkFolders) {
        rejectDelete(requestId, walk->folder, QStringLiteral("more than %1 folders to check").arg(_maxDeleteWalkFolders));
        return;
    }
    const auto [path, dirId] = walk->queue.takeFirst();
    ++walk->folders;
    list(requestId, path, PropfindJob::Depth::One,
        [this, requestId, walk, path = path, dirId = dirId](const Error &error, const RemoteItem &self, const QList<RemoteItem> &children) {
            if (error) {
                rejectDelete(requestId, walk->folder, QStringLiteral("could not list %1: %2").arg(path, error.message));
                return;
            }
            if (self.id != dirId) {
                rejectDelete(requestId, walk->folder, QStringLiteral("%1 is another item now").arg(path));
                return;
            }
            if (dirId == walk->folder.id) {
                // the DELETE's If-Match: the folder as walked
                walk->folderEtag = self.etag;
            }
            walk->entries += children.size();
            if (walk->entries > _maxDeleteWalkEntries) {
                rejectDelete(requestId, walk->folder, QStringLiteral("more than %1 entries to check").arg(_maxDeleteWalkEntries));
                return;
            }
            // read only: the store is not written; folder etags don't count, every entry's place, type and content do
            const bool opened = !neverOpened(dirId);
            for (const auto &child : children) {
                const auto stored = _store->item(child.id);
                if (!opened && !stored) {
                    // never given to the system: deleted with the folder it never opened
                    if (child.isDir) {
                        walk->queue.append({joinPath(path, child.name), child.id});
                    }
                    continue;
                }
                const bool known = stored && stored->parentId == dirId && stored->name == child.name && stored->isDir == child.isDir
                    && (child.isDir || versionOf(*stored).contentVersion == versionOf(rowFrom(child, dirId, child.name)).contentVersion);
                if (!known) {
                    if (!stored && _withheld.value(dirId).contains(child.name)) {
                        qCInfo(lcFpSpace) << "The withheld" << child.name << "(a name clash) blocks deleting" << walk->folder.name;
                    }
                    rejectDelete(requestId, walk->folder, QStringLiteral("%1 is not known as the server has it").arg(joinPath(path, child.name)));
                    return;
                }
                if (child.isDir) {
                    walk->queue.append({joinPath(path, child.name), child.id});
                }
            }
            walkBeforeDelete(requestId, walk);
        });
}

void SpaceBackend::sendDelete(quint64 requestId, const StoredItem &row, const QString &ifMatchEtag, const ItemVersion &baseVersion, bool retried)
{
    const auto relPath = _store->relativePath(row.id);
    if (!relPath) {
        endPending(requestId, noSuchItem(row.id));
        return;
    }
    runWrite(requestId, WriteVerb::Delete, *relPath, ifMatchEtag, [this, requestId, row, baseVersion, retried](const Error &error, const WriteReply &reply) {
        if (!error) {
            onDeleted(requestId, row.id);
            return;
        }
        if (error.code == ErrorCode::NoSuchItem) {
            onDeleteNotFound(requestId, row);
            return;
        }
        if (reply.httpStatus == 412 && row.isDir) {
            // changed inside since it was checked
            rejectDelete(requestId, row, QStringLiteral("changed on the server meanwhile (412)"));
            return;
        }
        if (reply.httpStatus != 412) {
            endPending(requestId, error);
            return;
        }
        // changed on the server since the stored version: is it still the content the system deletes?
        recheckDelete(requestId, row, baseVersion, retried);
    });
}

void SpaceBackend::recheckDelete(quint64 requestId, const StoredItem &toDelete, const ItemVersion &baseVersion, bool retried)
{
    const auto relPath = _store->relativePath(toDelete.id);
    if (!relPath) {
        endPending(requestId, noSuchItem(toDelete.id));
        return;
    }
    // what is listed is at relPath, where the store has the item now
    const StoredItem row = placedNow(toDelete);
    list(requestId, *relPath, PropfindJob::Depth::Zero,
        [this, requestId, row, baseVersion, retried](const Error &error, const RemoteItem &self, const QList<RemoteItem> &) {
            if (error.code == ErrorCode::NoSuchItem) {
                onDeleteNotFound(requestId, row);
                return;
            }
            if (error) {
                endPending(requestId, error);
                return;
            }
            if (self.id != row.id) {
                // moved away, something else at its path: a scan tells; nothing is deleted
                requestScan();
                endPending(requestId, {ErrorCode::CannotSynchronize, tr("%1 changed on the server, please try again").arg(row.name), {}});
                return;
            }
            bool othersChanged = false;
            const auto stored = storeRow(rowFrom(self, row.parentId, row.name), &othersChanged);
            if (!stored) {
                endPending(requestId, storeFailed());
                return;
            }
            if (othersChanged) {
                signalWorkingSet();
            }
            const auto action = ConflictPolicy::onDelete(false, baseVersion.contentVersion, versionOf(*stored).contentVersion);
            if (action == ConflictPolicy::DeleteAction::Delete && !retried) {
                if (stored->etag.isEmpty()) {
                    endPending(requestId, {ErrorCode::CannotSynchronize, tr("The server did not report a version of %1").arg(row.name), {}});
                    return;
                }
                // what the system deletes is what is there now (only metadata changed, or the store had no etag)
                sendDelete(requestId, *stored, stored->etag, baseVersion, true);
                return;
            }
            qCInfo(lcFpSpace) << "Not deleting" << row.id << row.name << ": changed on the server";
            endPending(requestId, {ErrorCode::DeletionRejected, tr("%1 was changed on the server").arg(row.name), toItem(*stored, writable())});
        });
}

void SpaceBackend::onDeleteNotFound(quint64 requestId, const StoredItem &row)
{
    // nothing at its path. The path may be stale: a folder above it renamed or moved on the server, which a scan learns from
    // that folder's parent only (the folder's own etag and listing stay as they were). Gone, as asked, only when its folder
    // is still where the store has it.
    const auto parentPath = _store->relativePath(row.parentId);
    if (!parentPath) {
        // the store has lost its folder meanwhile, and the item with it
        onDeleted(requestId, row.id);
        return;
    }
    list(requestId, *parentPath, PropfindJob::Depth::Zero, [this, requestId, row](const Error &error, const RemoteItem &parent, const QList<RemoteItem> &) {
        const auto current = _store->item(row.id);
        if (!error && parent.id == row.parentId && current && (current->parentId != row.parentId || current->name != row.name)) {
            // not at the path asked because a listing found it elsewhere meanwhile (renamed or moved): not gone
            qCInfo(lcFpSpace) << "Not deleting" << row.id << row.name << ": it is" << current->name << "now";
            endPending(requestId, {ErrorCode::CannotSynchronize, tr("%1 changed on the server, please try again").arg(row.name), {}});
            return;
        }
        if (!error && parent.id == row.parentId) {
            // 404 in its own folder: gone already, which is what was asked. Nothing was deleted, so the folder's etag stays: it is
            // listed again before it is trusted (the item may be back at its name by now)
            if (const auto folder = _store->item(row.parentId); folder && !folder->childrenEtag.isNull()) {
                _store->setChildrenEtag(folder->id, toBeListedAgain());
            }
            onDeleted(requestId, row.id);
            return;
        }
        if (error && error.code != ErrorCode::NoSuchItem) {
            endPending(requestId, error);
            return;
        }
        // tombstoning it would leave the store without an item the server still has: a scan tells where it is now
        qCInfo(lcFpSpace) << "Not deleting" << row.id << row.name << ": its folder is not where the store has it";
        requestScan();
        endPending(requestId, {ErrorCode::CannotSynchronize, tr("%1 changed on the server, please try again").arg(row.name), {}});
    });
}

void SpaceBackend::onDeleted(quint64 requestId, const QString &id)
{
    if (!_pending.count(requestId)) {
        return;
    }
    // the system deleted it already: nothing to tell it
    if (_store->tombstoneSubtree(id) < 0) {
        endPending(requestId, storeFailed());
        return;
    }
    endPending(requestId, {});
}

void SpaceBackend::performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion)
{
    const bool pin = actionId == actionPinId();
    if (!pin && actionId != actionUnpinId()) {
        qCWarning(lcFpSpace) << "Unknown action" << actionId;
        completion({ErrorCode::Unsupported, tr("The action %1 is not supported").arg(actionId), {}});
        return;
    }
    // the pin is ours to keep: no server, no host state needed
    for (const auto &id : itemIds) {
        if (!_store->item(id)) {
            completion(noSuchItem(id));
            return;
        }
    }
    const PinState state = pin ? PinState::AlwaysLocal : PinState::Inherited;
    bool changed = false;
    ItemStore::Transaction transaction(*_store);
    bool ok = true;
    for (const auto &id : itemIds) {
        const qint64 seq = _store->setPin(id, state);
        ok = ok && seq >= 0;
        changed = changed || seq > 0;
    }
    if (!ok || !transaction.commit()) {
        completion({ErrorCode::CannotSynchronize, tr("Could not record the change, please try again"), {}});
        return;
    }
    qCInfo(lcFpSpace) << (pin ? "Pinned" : "Unpinned") << itemIds;
    if (changed) {
        // the new content policy reaches the system through the change feed
        signalWorkingSet();
    }
    if (pin && _host && !_stopped) {
        for (const auto &id : itemIds) {
            _host->requestDownload(id);
        }
    }
    completion({});
}

void SpaceBackend::cancelTransfer(const QString &transferId)
{
    if (transferId.isEmpty()) {
        return;
    }
    QPointer<SpaceBackend> guard(this);
    // a transfer still running: its completion reports Cancelled
    _transfers->cancel(transferId);
    if (!guard) {
        return;
    }
    // a request of that transfer past or before its transfer (a listing, a MKCOL or MOVE, a checksum)
    std::vector<quint64> requests;
    for (const auto &[requestId, request] : _pending) {
        if (request.transferId == transferId) {
            requests.push_back(requestId);
        }
    }
    for (const auto requestId : requests) {
        if (!guard) {
            return;
        }
        endPending(requestId, {ErrorCode::Cancelled, tr("The transfer was cancelled"), {}});
    }
}
