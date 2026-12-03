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

#include "tusuploadjob.h"
#include "account.h"
#include "capabilities.h"
#include "common/asserts.h"
#include "common/checksums.h"
#include "common/utility.h"
#include "httplogger.h"
#include "networkjobs.h"
#include "owncloudpropagator_p.h"

namespace {

QByteArray uploadOffset()
{
    return QByteArrayLiteral("Upload-Offset");
}

void setTusVersionHeader(QNetworkRequest &req)
{
    req.setRawHeader(QByteArrayLiteral("Tus-Resumable"), QByteArrayLiteral("1.0.0"));
}
}

namespace OCC {
// be very verbose for now
Q_LOGGING_CATEGORY(lcTusUploadJob, "sync.networkjob.tusupload", QtDebugMsg)

TusUploadJob::TusUploadJob(Account *account, const QUrl &davUrl, const QString &relPath, const DeviceFactory &deviceFactory, qint64 size, qint64 mtime,
    const QByteArray &checksumHeader, QObject *parent)
    : QObject(parent)
    , _account(account)
    , _davUrl(davUrl)
    , _relPath(relPath)
    , _deviceFactory(deviceFactory)
    , _size(size)
    , _mtime(mtime)
    , _checksumHeader(checksumHeader)
{
}

TusUploadJob::~TusUploadJob()
{
    if (_currentRequest) {
        disconnect(_currentRequest, nullptr, this, nullptr);
        _currentRequest->abort();
    }
}

void TusUploadJob::setHeaders(const QMap<QByteArray, QByteArray> &headers)
{
    _headers = headers;
}

void TusUploadJob::setResumeUrl(const QUrl &url)
{
    _uploadUrl = url;
}

void TusUploadJob::start()
{
    if (!_uploadUrl.isEmpty()) {
        Q_ASSERT(_uploadUrl.isValid());
        startRequest(new SimpleNetworkJob(_account, _uploadUrl, {}, "HEAD", nullptr, {}, this));
    } else {
        startNextChunk();
    }
}

void TusUploadJob::abort()
{
    _aborted = true;
    if (_currentRequest) {
        disconnect(_currentRequest, nullptr, this, nullptr);
        _currentRequest->abort();
        _currentRequest = nullptr;
    }
}

QNetworkRequest TusUploadJob::prepareRequest(qint64 chunkSize) const
{
    QNetworkRequest request;
    for (auto it = _headers.cbegin(); it != _headers.cend(); ++it) {
        request.setRawHeader(it.key(), it.value());
    }

    request.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/offset+octet-stream"));
    request.setHeader(QNetworkRequest::ContentLengthHeader, QByteArray::number(chunkSize));
    request.setRawHeader(uploadOffset(), QByteArray::number(_offset));
    setTusVersionHeader(request);
    return request;
}

void TusUploadJob::startNextChunk()
{
    const qint64 chunkSize = [&] {
        auto chunkSize = _size - _offset;
        if (_account->capabilities().tusSupport().max_chunk_size) {
            chunkSize = std::min<qint64>(chunkSize, _account->capabilities().tusSupport().max_chunk_size);
        }
        return chunkSize;
    }();

    QNetworkRequest req = prepareRequest(chunkSize);
    QString deviceError;
    auto device = _deviceFactory(_offset, chunkSize, &deviceError);
    if (device && !device->isOpen() && !device->open(QIODevice::ReadOnly)) {
        deviceError = device->errorString();
        device.reset();
    }
    if (!device) {
        qCWarning(lcTusUploadJob) << "Could not prepare the upload device for" << _relPath << deviceError;
        _error = QNetworkReply::UnknownContentError;
        _errorString = deviceError;
        _lastRequest.clear();
        Q_EMIT finished();
        return;
    }

    SimpleNetworkJob *job;
    // a resumed upload the server holds nothing of yet continues at offset 0
    if (_offset != 0 || !_uploadUrl.isEmpty()) {
        qCDebug(lcTusUploadJob) << "Starting to patch upload:" << _relPath;
        job = new SimpleNetworkJob(_account, _uploadUrl, {}, "PATCH", device.get(), req, this);
    } else {
        Q_ASSERT(_account->capabilities().tusSupport().extensions.contains(QStringLiteral("creation-with-upload")));
        qCDebug(lcTusUploadJob) << "Starting creation with upload:" << _relPath;

        const auto checksumHeader = ChecksumHeader::parseChecksumHeader(_checksumHeader);
        QByteArrayList encodedMetaData;
        auto addMetaData = [&encodedMetaData](const QByteArray &key, const QByteArray &value) { encodedMetaData << key + ' ' + value.toBase64(); };
        addMetaData(QByteArrayLiteral("filename"), _relPath.toUtf8());
        // in difference to the old protocol the algorithm and the value are space seperated
        addMetaData(QByteArrayLiteral("checksum"), Utility::enumToString(checksumHeader.type()).toUtf8() + ' ' + checksumHeader.checksum());
        addMetaData(QByteArrayLiteral("mtime"), QByteArray::number(_mtime));

        req.setRawHeader(QByteArrayLiteral("Upload-Metadata"), encodedMetaData.join(','));
        req.setRawHeader(QByteArrayLiteral("Upload-Length"), QByteArray::number(_size));
        job = new SimpleNetworkJob(_account, _davUrl, {}, "POST", device.get(), req, this);
    }

    // The request owns its body from here on. AbstractNetworkJob takes it only once the request is
    // sent; a request that waits in a blocked JobQueue and is aborted or deleted there must not leak it.
    _currentBody = device.release();
    _currentBody->setParent(job);
    job->setPriority(QNetworkRequest::LowPriority);
    qCDebug(lcTusUploadJob) << "Offset:" << _offset << _offset / (_size + 1) * 100 << "Chunk:" << chunkSize << chunkSize / (_size + 1) * 100;

    // the offset of this request: _offset has moved on when a report arrives after the request finished
    job->addNewReplyHook([this, offset = _offset](QNetworkReply *reply) {
        connect(reply, &QNetworkReply::uploadProgress, this, [this, offset](qint64 bytesSent, qint64) { Q_EMIT progress(offset + bytesSent, _size); });
    });
    startRequest(job);
}

void TusUploadJob::startRequest(SimpleNetworkJob *job)
{
    _currentRequest = job;
    Q_EMIT requestStarted(job);
    connect(job, &SimpleNetworkJob::finishedSignal, this, &TusUploadJob::slotRequestFinished);
    // JobQueue::clear() aborts a request that waits in the queue, which deletes it without a finish
    connect(job, &QObject::destroyed, this, [this, job] {
        if (_currentRequest != job) {
            return;
        }
        qCWarning(lcTusUploadJob) << _relPath << "The request was deleted before it finished";
        _currentRequest = nullptr;
        _lastRequest.clear();
        _error = QNetworkReply::OperationCanceledError;
        _errorString = tr("The request was cancelled");
        Q_EMIT finished();
    });
    job->start();
}

void TusUploadJob::slotRequestFinished()
{
    SimpleNetworkJob *job = qobject_cast<SimpleNetworkJob *>(sender());
    Q_ASSERT(job);
    _currentRequest = nullptr;
    _lastRequest = job;
    // SimpleNetworkJob closed it already; the file is free before anyone hears of the result
    if (_currentBody) {
        _currentBody->close();
        _currentBody.clear();
    }
    qCDebug(lcTusUploadJob) << _relPath << HttpLogger::requestVerb(*job->reply());

    _httpStatusCode = job->reply()->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

    const QNetworkReply::NetworkError err = job->reply()->error();
    if (err != QNetworkReply::NoError) {
        // try to get the offset if possible, only try once
        if (err == QNetworkReply::TimeoutError && !_uploadUrl.isEmpty() && HttpLogger::requestVerb(*job->reply()) != "HEAD") {
            qCWarning(lcTusUploadJob) << _relPath << "Encountered a timeout -> get progress for" << _uploadUrl;
            QNetworkRequest req;
            setTusVersionHeader(req);
            startRequest(new SimpleNetworkJob(_account, _uploadUrl, {}, "HEAD", nullptr, req, this));
            return;
        }
        _error = err;
        _errorString = job->errorString();
        Q_EMIT finished();
        return;
    }

    const qint64 offset = job->reply()->rawHeader(uploadOffset()).toLongLong();
    if (offset < 0 || offset > _size) {
        qCWarning(lcTusUploadJob) << _relPath << "The server reported the offset" << offset << "of" << _size;
        _lastRequest.clear();
        _error = QNetworkReply::ProtocolFailure;
        _errorString = tr("The server reported an upload offset of %1 bytes for a file of %2 bytes").arg(offset).arg(_size);
        Q_EMIT finished();
        return;
    }
    _offset = offset;
    // first response after a POST request
    if (_uploadUrl.isEmpty()) {
        _uploadUrl = job->reply()->header(QNetworkRequest::LocationHeader).toUrl();
    }

    Q_EMIT offsetConfirmed(_offset);
    if (_aborted) {
        return;
    }

    if (_offset != _size) {
        startNextChunk();
        return;
    }

    _etag = getEtagFromReply(job->reply());
    _fileId = job->reply()->rawHeader("OC-FileID");
    Q_EMIT finished();
}

}
