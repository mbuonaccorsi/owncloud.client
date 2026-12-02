/*
 * Copyright (C) by Hannah von Reth <hannah.vonreth@owncloud.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 * or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 * for more details.
 */

#pragma once

#include "abstractnetworkjob.h"
#include "owncloudlib.h"

#include <QNetworkReply>
#include <QPointer>
#include <QUrl>

#include <functional>
#include <memory>

namespace OCC {
Q_DECLARE_LOGGING_CATEGORY(lcTusUploadJob)

class Account;
class SimpleNetworkJob;

/**
 * @brief A resumable upload with the TUS protocol, independent of the sync engine
 * @ingroup libsync
 *
 * Without a resume URL the upload starts with a creation-with-upload POST to the dav URL, which
 * carries the first chunk. With one it asks the server for the offset with a HEAD first. Further
 * chunks go up with PATCH to the upload URL. Chunks are limited by tusSupport().max_chunk_size
 * of the account's capabilities.
 *
 * The job holds no file open. Right before each POST or PATCH it asks the device factory for the
 * chunk's content; that request owns the device and closes it when it finishes, before any signal
 * of this job. The HEAD requests open nothing.
 *
 * Every request is a SimpleNetworkJob, a child of this object. After each successful request the
 * offset the server reported becomes offset() and offsetConfirmed() is emitted. finished() is
 * emitted once, when the server holds the whole file or a request failed; uploadUrl() and offset()
 * then tell where to resume. A request after the creation that fails with
 * QNetworkReply::TimeoutError is followed by one HEAD of uploadUrl() for the offset before the upload goes on or fails.
 * A request waiting in the account's blocked JobQueue that the queue drops (JobQueue::clear()) ends
 * the job with OperationCanceledError and no lastRequest(). A server offset below 0 or beyond size()
 * ends it with ProtocolFailure and no lastRequest(); offset() keeps the last valid one, and the
 * upload URL is not worth resuming.
 */
class OWNCLOUDSYNC_EXPORT TusUploadJob : public QObject
{
    Q_OBJECT
public:
    /**
     * Returns the content of one chunk: @p size bytes from @p offset of the file, as a readable,
     * seekable device (opened read-only by the job if it isn't open). On failure it returns null
     * and may set @p error; the job then ends with finished(), error() UnknownContentError,
     * errorString() the message, and no lastRequest().
     */
    using DeviceFactory = std::function<std::unique_ptr<QIODevice>(qint64 offset, qint64 size, QString *error)>;

    /**
     * @param davUrl the WebDAV root the upload is created at
     * @param relPath the file's path below davUrl, sent as the "filename" metadata
     * @param deviceFactory called for each POST and PATCH, see DeviceFactory
     * @param size the number of bytes to upload
     * @param mtime the modification time, sent as metadata
     * @param checksumHeader the transmission checksum ("<type>:<checksum>"), sent as metadata
     */
    TusUploadJob(Account *account, const QUrl &davUrl, const QString &relPath, const DeviceFactory &deviceFactory, qint64 size, qint64 mtime,
        const QByteArray &checksumHeader, QObject *parent = nullptr);
    ~TusUploadJob() override;

    /// Extra headers for the POST and the PATCH requests, set before the TUS ones.
    void setHeaders(const QMap<QByteArray, QByteArray> &headers);

    /// Resume the upload at this URL: start() asks for the offset with a HEAD instead of creating a new upload.
    void setResumeUrl(const QUrl &url);

    /// Starts the upload. If the first chunk's device can't be had, finished() is emitted from here.
    void start();

    /**
     * Stops the upload and cancels the request in flight. Nothing is emitted afterwards. Requests
     * cancelled by other means (AbstractNetworkJob::abort()) end in finished() with an error.
     */
    void abort();

    /// The URL of the upload on the server: the resume URL, or the Location of the creation POST.
    QUrl uploadUrl() const { return _uploadUrl; }
    /// The number of bytes the server confirmed.
    qint64 offset() const { return _offset; }
    qint64 size() const { return _size; }

    /// NoError once the upload completed.
    QNetworkReply::NetworkError error() const { return _error; }
    QString errorString() const { return _errorString; }
    /// The HTTP status of the last request.
    int httpStatusCode() const { return _httpStatusCode; }

    /// From the reply that completed the upload; may be empty.
    QString etag() const { return _etag; }
    QByteArray fileId() const { return _fileId; }

    /**
     * The request that finished last. Valid while offsetConfirmed() and finished() are emitted,
     * for callers that need the reply itself; null afterwards.
     */
    SimpleNetworkJob *lastRequest() const { return _lastRequest; }

Q_SIGNALS:
    /**
     * A request was started; for callers that track or abort network jobs. Emitted before this job
     * connects to the request, so the caller's connections to it run first.
     */
    void requestStarted(AbstractNetworkJob *job);

    /**
     * The server confirmed @p offset bytes (after the creation POST, each PATCH, and the resume
     * HEAD). Emitted before the next chunk starts and before finished(); abort() here stops the upload.
     */
    void offsetConfirmed(qint64 offset);

    /// @p bytesSent (the confirmed offset plus what the current request sent) of @p total bytes.
    void progress(qint64 bytesSent, qint64 total);

    void finished();

private:
    void startNextChunk();
    void startRequest(SimpleNetworkJob *job);
    void slotRequestFinished();
    QNetworkRequest prepareRequest(qint64 chunkSize) const;

    Account *_account;
    QUrl _davUrl;
    QString _relPath;
    DeviceFactory _deviceFactory;
    qint64 _size;
    qint64 _mtime;
    QByteArray _checksumHeader;
    QMap<QByteArray, QByteArray> _headers;

    QUrl _uploadUrl;
    qint64 _offset = 0;
    bool _aborted = false;

    /// The request in flight; cleared when it finishes, is aborted here, or is deleted.
    SimpleNetworkJob *_currentRequest = nullptr;
    QPointer<QIODevice> _currentBody;
    QPointer<SimpleNetworkJob> _lastRequest;

    QNetworkReply::NetworkError _error = QNetworkReply::NoError;
    QString _errorString;
    int _httpStatusCode = 0;
    QString _etag;
    QByteArray _fileId;
};

}
