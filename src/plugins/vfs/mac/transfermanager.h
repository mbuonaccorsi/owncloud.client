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
class AbstractNetworkJob;
class Account;
class TusUploadJob;
}

namespace OCC::FileProvider {

class ItemStore;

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
 *
 * Resumable uploads (TUS, see upload()): with a store set by setResumeStore() and a parent id given
 * to upload(), an interrupted TUS upload leaves a row in the store's uploads table, and a later
 * upload() of the same content to the same target, also after a restart, continues it where the
 * server stopped. Downloads are never resumed: the extension hands a fresh file per fetch.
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
     * The resumable upload() takes an UploadResultCompletion, which also has the checksum sent.
     */
    using UploadCompletion = std::function<void(const Error &error, const QString &etag, const QString &fileId, int httpStatus)>;

    /// What an upload ended with, for the resumable upload(); all empty (httpStatus: see below) on failure.
    struct UploadResult
    {
        /// The server's (normalised) etag of the uploaded content, from OC-ETag, else ETag. May be empty
        /// on success too: oCIS sends none when a TUS upload completes.
        QString etag;
        /// OC-FileId; empty when the server sent none (oCIS: for a file a TUS upload created).
        QString fileId;
        /// The status of the last request (the PUT, or the TUS request that ended the upload), also on
        /// failure; 0 when no reply arrived (cancelled, unreachable, never sent).
        int httpStatus = 0;
        /** The transmission checksum header ("SHA1:...", the account's preferred upload type) of
         * exactly the bytes sent; empty when none was sent (checksums disabled or the type unsupported).
         *
         * When etag is empty (or doesn't tell), this is what to compare with the checksum of the same
         * type in the item's PROPFIND oc:checksums: equal means the server holds what was sent, else
         * the content changed on the server meanwhile (ruling 13's "changed since" check).
         */
        QByteArray checksum;
    };
    using UploadResultCompletion = std::function<void(const Error &error, const UploadResult &result)>;

    static constexpr int DefaultMaxConcurrent = 4;
    /// Confirmations without progress (see the resumable upload()) before the upload starts over (once) or fails.
    static constexpr int MaxResumesWithoutProgress = 3;
    /// Timeouts in a row without progress within one TusUploadJob before the upload ends with ServerUnreachable.
    static constexpr int MaxNetworkFailuresPerJob = 10;
    /// Upload rows older than this (or than the server's Upload-Expires) are dropped, not resumed.
    static constexpr std::chrono::hours UploadRowLifetime{7 * 24};
    /// Without a max_chunk_size from the server, files larger than this go with TUS (in one request; as the classic client's initial chunk).
    static constexpr qint64 DefaultTusChunkSize = 10 * 1000 * 1000;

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

    /** Upload rows go to store, under spaceId; nullptr: no upload is resumable, and none goes with TUS.
     *
     * The store must outlive the manager or be replaced first. Deletes the expired rows, of every Space.
     */
    void setResumeStore(ItemStore *store, const QString &spaceId);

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
     *
     * These two overloads always PUT; only the resumable upload() below uses TUS.
     */
    void upload(Account *account, const QUrl &davUrl, const QString &relPath, int fd, qint64 mtime, std::optional<QString> ifMatchEtag,
        const QString &transferId, UploadCompletion completion);

    /** upload(), and with ifNoneMatchAny "If-None-Match: *": a server that honours it creates the file only
     * when nothing has the name, else 412 (→ VersionConflict, meaning here: the name is taken). For a PUT
     * that must never overwrite (a new file, a conflict copy, a re-creation). Not a guarantee: oCIS ignores
     * If-None-Match on PUT and on TUS (its WebDAV layer never passes it on, as read in its source), so
     * there an existing file of that name is overwritten; callers check the name first. ifNoneMatchAny and
     * a non-empty ifMatchEtag exclude each other: both → CannotSynchronize, synchronously.
     */
    void upload(Account *account, const QUrl &davUrl, const QString &relPath, int fd, qint64 mtime, std::optional<QString> ifMatchEtag, bool ifNoneMatchAny,
        const QString &transferId, UploadCompletion completion);

    /** upload(), resumable, with the result as UploadResult.
     *
     * parentId (the target's parent item) and the last segment of relPath, with the store's Space,
     * identify the target; with size, mtime and checksum they are the fingerprint of the row a TUS
     * upload keeps in the store set by setResumeStore().
     *
     * TUS instead of the PUT (TusUploadJob: creation-with-upload POST to davUrl, then PATCH per
     * chunk) when all hold: the upload is resumable (a store is set, parentId is not empty, and no
     * other running TUS upload has the same target); the account's capabilities offer TUS with
     * creation-with-upload; the file is larger than one chunk (tus_support max_chunk_size, else
     * DefaultTusChunkSize); a checksum is sent (it is part of the creation and of the fingerprint);
     * mtime is positive (TUS always sends one); and no If-Match is asked for. If-Match uploads stay
     * on PUT: oCIS checks If-Match on a TUS POST only against an existing file and only at creation,
     * not when the upload completes and not on a file deleted since, unlike a PUT.
     * If-None-Match: * goes with the POST (and the PATCHes, which TUS servers ignore it on); a 412
     * there is VersionConflict, as for the PUT. oCIS ignores If-None-Match on both (its WebDAV layer
     * never passes it on, as read in its source), so there it guards nothing on either path.
     * Errors as for the PUT, the POST's status deciding. The source is checked for changes before
     * every chunk. The request timeout and watchdog are those of a PUT of the whole file.
     *
     * A row with the same fingerprint that hasn't expired is resumed: HEAD of its upload URL, then
     * PATCH from the server's offset. A resumed upload the HEAD says is complete already (the reply to
     * its last chunk was lost) is not a success: the file was the sent one when it completed, but
     * anything may have been written to the name since. It ends with CannotSynchronize, the row is
     * dropped, and the caller looks at what the server has. A row of the target with another fingerprint, or expired, is
     * dropped and the upload starts anew. A row expires UploadRowLifetime after the creation, or at
     * the server's Upload-Expires if that is earlier.
     * After the POST: a resumed upload URL answered with a 4xx other than 401, 409, 423 and 429
     * (gone, expired token, refused) drops the row and starts the upload over, once; a 401 goes
     * the credentials' way (NotAuthenticated, row kept); 404 or 410 for a URL of this call's own
     * POST drops the row → CannotSynchronize; 409 (offset conflict) → CannotSynchronize; a bad
     * offset (ProtocolFailure) drops the row → CannotSynchronize. The row is also dropped on
     * success and when the source changed. It is kept on every other failure, cancel() and
     * abortAll() included.
     *
     * No-progress guard, against a server that never takes the rest: a resume HEAD that reports
     * less than the highest offset confirmed so far (the server lost bytes it had confirmed), and a
     * PATCH answered without taking a byte, count; an offset above the highest one resets the count.
     * The one that makes the count exceed MaxResumesWithoutProgress starts the upload over once (a
     * new POST; the row remembers it), the next one fails it with CannotSynchronize and drops the
     * row. The count is kept in the row, so it holds across upload() calls. Network errors,
     * timeouts and cancellations don't count: within one TusUploadJob, more than
     * MaxNetworkFailuresPerJob timeouts in a row that the following HEAD shows took no bytes end
     * the upload with ServerUnreachable and keep the row.
     */
    void upload(Account *account, const QUrl &davUrl, const QString &relPath, const QString &parentId, int fd, qint64 mtime,
        std::optional<QString> ifMatchEtag, bool ifNoneMatchAny, const QString &transferId, UploadResultCompletion completion);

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
    /// Whether the upload goes with TUS (see upload()).
    bool usesTus(const Transfer *upload) const;
    /// Another running upload is resumable and has the same target.
    bool targetInUse(const Transfer *upload) const;
    void startPut(Transfer *transfer);
    /// Looks up the upload row, then starts a TusUploadJob.
    void startTus(Transfer *transfer);
    /// Starts a TusUploadJob: resuming the upload's row when resume is set, else creating a new upload.
    void startTusJob(Transfer *transfer, bool resume);
    void onTusRequestStarted(Transfer *transfer, AbstractNetworkJob *request);
    void onTusOffsetConfirmed(Transfer *transfer, qint64 offset);
    void onTusFinished(Transfer *transfer);
    /// Discards the TusUploadJob and starts a new upload (a new POST); the row keeps its fingerprint and restarted.
    void startTusOver(Transfer *transfer);
    /// Aborts and deletes the transfer's TusUploadJob (later when inside its signal), closing the chunk it sends.
    void discardTus(Transfer *transfer);
    /// Writes the upload row; does nothing without a store or parent id.
    void saveUploadRow(Transfer *transfer);
    void removeUploadRow(Transfer *transfer);
    /// Whether the upload's source still has the size and mtime its checksum was taken at; else completes it with CannotSynchronize.
    bool sourceUnchanged(Transfer *upload, int fd);
    /// The handlers every running request needs: its destruction, then those of watchTransfer().
    void watchJob(Transfer *transfer, std::chrono::seconds timeout);
    /// A failed credential refresh while transfer->job is parked, and the watchdog.
    void watchTransfer(Transfer *transfer, std::chrono::seconds timeout);
    void onDownloadFinished(Transfer *transfer);
    void onUploadFinished(Transfer *transfer);
    /// Removes the transfer from the queues, aborts its job, closes its descriptor and calls its completion. No-op when already completed.
    void complete(Transfer *transfer, const Error &error, const Result &result);
    void complete(Transfer *transfer, const Error &error);

    ItemStore *_store = nullptr;
    QString _spaceId;
    std::vector<std::unique_ptr<Transfer>> _queued;
    std::vector<std::unique_ptr<Transfer>> _running;
    int _maxConcurrent = DefaultMaxConcurrent;
    std::chrono::seconds _timeout;
    bool _shuttingDown = false;
    /// the jobs whose signals are being handled, innermost last
    std::vector<const QObject *> _emittingJobs;
};

}
