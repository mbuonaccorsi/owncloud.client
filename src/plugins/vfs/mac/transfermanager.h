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
#include <optional>
#include <vector>

namespace OCC {
class Account;
}

namespace OCC::FileProvider {

/** Runs the content transfers of one Space: GETs into and PUTs from descriptors handed over by the extension.
 *
 * Main thread only. At most maxConcurrent() transfers, downloads and uploads together, run at once
 * (default 4); the rest wait in FIFO order. Every completion is invoked exactly once, on the main
 * thread, possibly synchronously from download(), upload() or cancel(). A completion may start or
 * cancel transfers and may destroy the manager.
 *
 * The callee owns the descriptor: it is closed on every path, before the completion runs.
 *
 * Network jobs are not children of the manager; an ended transfer's job is aborted and deleted, so a
 * job parked in the account's JobQueue for a credential refresh is never retried for it.
 * Credentials: AbstractCredentials::authenticationFailed (every failed refresh attempt) ends the
 * transfers parked in the JobQueue for that refresh: NotAuthenticated when the credentials are gone
 * (signed out), else ServerUnreachable; streaming transfers carry on. A transfer whose request makes
 * no progress for watchdogInterval() of its timeout (remotelisting.h; time parked in the JobQueue
 * included) ends with NotAuthenticated while the account waits for credentials, else ServerUnreachable.
 * Owners should still call abortAll({ErrorCode::NotAuthenticated}) when the account is signed out,
 * so that transfers end at once.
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

    /** (error, etag, fileId, httpStatus) of a finished upload.
     *
     * etag: the server's (normalised) etag of the uploaded content, from OC-ETag, else ETag;
     * fileId: OC-FileId, empty when the server sent none; httpStatus: the PUT's status, also on
     * failure (0 when no reply arrived: cancelled, unreachable, never sent). etag and fileId are
     * empty on failure. The owner re-lists the item afterwards (ruling 13).
     */
    using UploadCompletion = std::function<void(const Error &error, const QString &etag, const QString &fileId, int httpStatus)>;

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

    /** PUT the content of fd to davUrl + relPath.
     *
     * The callee owns the descriptor: it must be a readable regular file, which is sent whole,
     * whatever its offset (anything else completes synchronously with CannotSynchronize).
     * Headers: X-OC-Mtime = mtime (seconds since the epoch; omitted when not positive);
     * If-Match: "<etag>" only when ifMatchEtag holds a non-empty etag (quotes optional; "*" is sent
     * as is), so a new file is created without one; OC-Checksum: the content's checksum in the
     * account's preferred upload type (Capabilities::uploadChecksumType(); none when
     * OWNCLOUD_DISABLE_CHECKSUM_UPLOAD is set), for the server's integrity check only — the stored
     * checksum comes from the listing.
     * The checksum is computed before the request, on a thread from a duplicate of the descriptor
     * that the thread closes when it ends; it counts against the concurrency limit, not against
     * the watchdog. A file that can't be read → CannotSynchronize.
     * The file's size and mtime are taken when the checksum is; exactly that many bytes are sent
     * (Content-Length and OC-Total-Length). Before every send, also a JobQueue retry after a
     * credential refresh, they are checked again: a file changed meanwhile → CannotSynchronize
     * (retryable: the system issues the write again with the new content).
     * The request timeout is timeout(), raised by 3 minutes per GB up to 30 minutes as the classic
     * client does for the server's post-upload work.
     * Success needs a 2xx with an etag (a 2xx without one → CannotSynchronize; a 3xx →
     * ServerUnreachable). Errors: 412 → VersionConflict, 404 and 409 (parent gone) → NoSuchItem,
     * 507 → InsufficientQuota, 401 → NotAuthenticated, 403 → NotPermitted, the rest as
     * errorForFailedRequest() (remotelisting.h). cancel() → Cancelled.
     */
    void upload(Account *account, const QUrl &davUrl, const QString &relPath, int fd, qint64 mtime, std::optional<QString> ifMatchEtag,
        const QString &transferId, UploadCompletion completion);

    /** upload(), and with ifNoneMatchAny "If-None-Match: *": the server creates the file only when nothing has
     * the name, else 412 (→ VersionConflict, meaning here: the name is taken). For a PUT that must never
     * overwrite (a new file, a conflict copy, a re-creation). ifNoneMatchAny and a non-empty ifMatchEtag
     * exclude each other: both → CannotSynchronize, synchronously.
     */
    void upload(Account *account, const QUrl &davUrl, const QString &relPath, int fd, qint64 mtime, std::optional<QString> ifMatchEtag, bool ifNoneMatchAny,
        const QString &transferId, UploadCompletion completion);

    /// Cancels every queued or running transfer with this id (completion: Cancelled). Unknown ids are a no-op.
    void cancel(const QString &transferId);

    /// Ends every queued and running transfer with error (e.g. ServerUnreachable from SpaceService::stop()).
    void abortAll(const Error &error);

    /// Applies to transfers started afterwards; raising it starts queued ones.
    void setMaxConcurrent(int max);
    int maxConcurrent() const { return _maxConcurrent; }

    /** The network timeout of each request (QNetworkRequest::transferTimeout: without progress for this long).
     *
     * Defaults to AbstractNetworkJob::httpTimeout; uploads of large files get more (see upload()).
     * A timeout completes with ServerUnreachable. Also sets the watchdog of transfers started
     * afterwards (see the class comment).
     */
    void setTimeout(std::chrono::seconds timeout);
    std::chrono::seconds timeout() const { return _timeout; }

    int runningCount() const { return static_cast<int>(_running.size()); }
    int queuedCount() const { return static_cast<int>(_queued.size()); }

Q_SIGNALS:
    /// Bytes received (download) or sent (upload) so far; total is -1 while unknown.
    void progress(const QString &transferId, qint64 done, qint64 total);

private:
    struct Transfer;
    /// what a transfer ends with; each completion takes its part
    struct Result;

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

    Transfer *find(quint64 serial) const;
    void enqueue(std::unique_ptr<Transfer> transfer);
    void startQueued();
    void start(std::unique_ptr<Transfer> transfer);
    void startDownload(Transfer *transfer);
    void startUpload(Transfer *transfer);
    void onHashed(Transfer *transfer);
    void startPut(Transfer *transfer);
    /// Whether the upload's source still has the size and mtime its checksum was taken at; else completes it with CannotSynchronize.
    bool sourceUnchanged(Transfer *upload, int fd);
    /// The handlers every running request needs: its destruction, a failed credential refresh, the watchdog.
    void watchJob(Transfer *transfer, std::chrono::seconds timeout);
    void onDownloadFinished(Transfer *transfer);
    void onUploadFinished(Transfer *transfer);
    /// Removes the transfer from the queues, aborts its job, closes its descriptor and calls its completion. No-op when already completed.
    void complete(Transfer *transfer, const Error &error, const Result &result);
    void complete(Transfer *transfer, const Error &error);

    std::vector<std::unique_ptr<Transfer>> _queued;
    std::vector<std::unique_ptr<Transfer>> _running;
    int _maxConcurrent = DefaultMaxConcurrent;
    std::chrono::seconds _timeout;
    bool _shuttingDown = false;
    /// the jobs whose signals are being handled, innermost last
    std::vector<const QObject *> _emittingJobs;
};

}
