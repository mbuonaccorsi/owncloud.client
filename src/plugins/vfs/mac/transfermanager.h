// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fptypes.h"

#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QUrl>

#include <chrono>
#include <functional>
#include <memory>
#include <vector>

namespace OCC {
class Account;
}

namespace OCC::FileProvider {

/** Runs the content transfers of one Space: GETs into descriptors handed over by the extension.
 *
 * Main thread only. At most maxConcurrent() transfers run at once (default 4); the rest wait in
 * FIFO order. Every completion is invoked exactly once, on the main thread, possibly synchronously
 * from download() or cancel(). A completion may start or cancel transfers and may destroy the manager.
 *
 * The callee owns the descriptor: it is closed on every path, before the completion runs.
 *
 * Network jobs are not children of the manager; an ended transfer's job is aborted and deleted, so a
 * job parked in the account's JobQueue for a credential refresh is never retried for it.
 * Credentials: AbstractCredentials::authenticationFailed (every failed refresh attempt) ends the
 * downloads parked in the JobQueue for that refresh: NotAuthenticated when the credentials are gone
 * (signed out), else ServerUnreachable; streaming downloads carry on. A download that makes no
 * progress for watchdogInterval(timeout()) (remotelisting.h; time parked in the JobQueue included)
 * ends with NotAuthenticated while the account waits for credentials, else ServerUnreachable. Owners should still call
 * abortAll({ErrorCode::NotAuthenticated}) when the account is signed out, so that transfers end at once.
 */
class TransferManager : public QObject
{
    Q_OBJECT
public:
    /** (error, etag, size, mtime, checksum) of a finished download.
     *
     * etag: the server's (normalised) etag of what was downloaded; size: the bytes written;
     * mtime: seconds since the epoch from Last-Modified, 0 when the server sent none;
     * checksum: the validated transmission checksum header ("SHA1:abc..."), empty when the
     * server sent none. All but error are empty on failure.
     * The returned transmission checksum must not be written into the store's checksum column
     * (contentVersion comes from the listing's oc:checksums).
     */
    using DownloadCompletion = std::function<void(const Error &error, const QString &etag, qint64 size, qint64 mtime, const QByteArray &checksum)>;

    static constexpr int DefaultMaxConcurrent = 4;

    explicit TransferManager(QObject *parent = nullptr);
    /// Completes every pending transfer with Cancelled. Owners that can't take a callback here call abortAll() first.
    ~TransferManager() override;

    /** GET davUrl + relPath into fd.
     *
     * The descriptor is written from its current offset (the extension hands over a fresh file).
     * expectedEtag: empty accepts whatever the server has (plan §4.4: a newer version is fine);
     * non-empty fails with VersionConflict when the server's etag differs, before a byte is written.
     * The body is validated like propagatedownload.cpp: OC-Checksum (best of), else Content-MD5;
     * a mismatch, a short body, a 2xx without an etag or a local write failure → CannotSynchronize.
     * Success needs a 2xx: the AccessManager doesn't follow redirects, and a 3xx (captive portal,
     * login redirect) → ServerUnreachable. HTTP and network errors map as errorForFailedRequest()
     * (remotelisting.h): 404 → NoSuchItem, 401 → NotAuthenticated, unreachable or timed out →
     * ServerUnreachable. cancel() → Cancelled.
     *
     * The checksum is computed while the bytes are written, so a write-only descriptor works.
     */
    void download(Account *account, const QUrl &davUrl, const QString &relPath, int fd, const QString &expectedEtag, const QString &transferId,
        DownloadCompletion completion);

    /// Cancels every queued or running transfer with this id (completion: Cancelled). Unknown ids are a no-op.
    void cancel(const QString &transferId);

    /// Ends every queued and running transfer with error (e.g. ServerUnreachable from SpaceService::stop()).
    void abortAll(const Error &error);

    /// Applies to transfers started afterwards; raising it starts queued ones.
    void setMaxConcurrent(int max);
    int maxConcurrent() const { return _maxConcurrent; }

    /** The network timeout of each request (QNetworkRequest::transferTimeout: without progress for this long).
     *
     * Defaults to AbstractNetworkJob::httpTimeout. A timeout completes with ServerUnreachable.
     * Also sets the watchdog of transfers started afterwards (see the class comment).
     */
    void setTimeout(std::chrono::seconds timeout);
    std::chrono::seconds timeout() const { return _timeout; }

    int runningCount() const { return static_cast<int>(_running.size()); }
    int queuedCount() const { return static_cast<int>(_queued.size()); }

Q_SIGNALS:
    /// Bytes received so far; total is -1 while unknown.
    void progress(const QString &transferId, qint64 done, qint64 total);

private:
    struct Download;

    /// Marks code running inside a signal of job (nullptr: of unknown origin, e.g. the credentials'):
    /// that job (nullptr: every job) is then deleted later, any other at once.
    class JobCallbackScope
    {
    public:
        JobCallbackScope(TransferManager *manager, const QObject *job);
        ~JobCallbackScope();

    private:
        QPointer<TransferManager> _manager;
    };

    Download *find(quint64 serial) const;
    void startQueued();
    void start(std::unique_ptr<Download> download);
    void onDownloadFinished(Download *download);
    /// Removes the download from the queues, aborts its job, closes its descriptor and calls its completion. No-op when already completed.
    void complete(Download *download, const Error &error, const QString &etag = {}, qint64 size = 0, qint64 mtime = 0, const QByteArray &checksum = {});

    std::vector<std::unique_ptr<Download>> _queued;
    std::vector<std::unique_ptr<Download>> _running;
    int _maxConcurrent = DefaultMaxConcurrent;
    std::chrono::seconds _timeout;
    bool _shuttingDown = false;
    /// the jobs whose signals are being handled, innermost last
    std::vector<const QObject *> _emittingJobs;
};

}
