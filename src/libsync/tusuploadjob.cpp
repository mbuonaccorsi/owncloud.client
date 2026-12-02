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

/**
 * One chunk of the upload: the range [start, start + size) of the source device. Owned by the
 * request that sends it; closing it leaves the source open.
 */
class ChunkDevice : public QIODevice
{
public:
    ChunkDevice(QIODevice *source, qint64 start, qint64 size)
        : _source(source)
        , _start(start)
        , _size(size)
    {
    }

    bool isSequential() const override { return false; }
    qint64 size() const override { return _size; }
    bool atEnd() const override { return _read >= _size; }
    qint64 bytesAvailable() const override { return _size - _read + QIODevice::bytesAvailable(); }

    bool seek(qint64 pos) override
    {
        if (pos < 0 || pos > _size || !QIODevice::seek(pos)) {
            return false;
        }
        _read = pos;
        return true;
    }

protected:
    qint64 readData(char *data, qint64 maxLen) override
    {
        if (!_source) {
            setErrorString(QStringLiteral("The upload's source device is gone"));
            return -1;
        }
        if (_size - _read <= 0) {
            return -1;
        }
        maxLen = qMin(maxLen, _size - _read);
        if (_source->pos() != _start + _read && !_source->seek(_start + _read)) {
            setErrorString(_source->errorString());
            return -1;
        }
        const qint64 count = _source->read(data, maxLen);
        if (count < 0) {
            setErrorString(_source->errorString());
            return -1;
        }
        _read += count;
        return count;
    }

    qint64 writeData(const char *, qint64) override { return -1; }

private:
    QPointer<QIODevice> _source;
    qint64 _start;
    qint64 _size;
    qint64 _read = 0;
};

}

namespace OCC {
// be very verbose for now
Q_LOGGING_CATEGORY(lcTusUploadJob, "sync.networkjob.tusupload", QtDebugMsg)

TusUploadJob::TusUploadJob(Account *account, const QUrl &davUrl, const QString &relPath, std::unique_ptr<QIODevice> device, qint64 size, qint64 mtime,
    const QByteArray &checksumHeader, QObject *parent)
    : QObject(parent)
    , _account(account)
    , _davUrl(davUrl)
    , _relPath(relPath)
    , _device(std::move(device))
    , _size(size)
    , _mtime(mtime)
    , _checksumHeader(checksumHeader)
{
}

TusUploadJob::~TusUploadJob()
{
    // the request's chunk device reads from _device, which goes first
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
    if (!_device->isOpen() && !_device->open(QIODevice::ReadOnly)) {
        qCWarning(lcTusUploadJob) << "Could not open the upload device:" << _device->errorString();
        _error = QNetworkReply::UnknownContentError;
        _errorString = _device->errorString();
        Q_EMIT finished();
        return;
    }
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
        _currentRequest.clear();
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
    auto *device = new ChunkDevice(_device.get(), _offset, chunkSize);
    device->open(QIODevice::ReadOnly);

    SimpleNetworkJob *job;
    // a resumed upload the server holds nothing of yet continues at offset 0
    if (_offset != 0 || !_uploadUrl.isEmpty()) {
        qCDebug(lcTusUploadJob) << "Starting to patch upload:" << _relPath;
        job = new SimpleNetworkJob(_account, _uploadUrl, {}, "PATCH", device, req, this);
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
        job = new SimpleNetworkJob(_account, _davUrl, {}, "POST", device, req, this);
    }

    job->setPriority(QNetworkRequest::LowPriority);
    qCDebug(lcTusUploadJob) << "Offset:" << _offset << _offset / (_size + 1) * 100 << "Chunk:" << chunkSize << chunkSize / (_size + 1) * 100;

    job->addNewReplyHook([this](QNetworkReply *reply) {
        connect(reply, &QNetworkReply::uploadProgress, this, [this](qint64 bytesSent, qint64) { Q_EMIT progress(_offset + bytesSent, _size); });
    });
    startRequest(job);
}

void TusUploadJob::startRequest(SimpleNetworkJob *job)
{
    _currentRequest = job;
    Q_EMIT requestStarted(job);
    connect(job, &SimpleNetworkJob::finishedSignal, this, &TusUploadJob::slotRequestFinished);
    job->start();
}

void TusUploadJob::slotRequestFinished()
{
    SimpleNetworkJob *job = qobject_cast<SimpleNetworkJob *>(sender());
    Q_ASSERT(job);
    _currentRequest.clear();
    _lastRequest = job;
    qCDebug(lcTusUploadJob) << _relPath << HttpLogger::requestVerb(*job->reply());

    _httpStatusCode = job->reply()->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

    const QNetworkReply::NetworkError err = job->reply()->error();
    if (err != QNetworkReply::NoError) {
        // try to get the offset if possible, only try once
        if (err == QNetworkReply::TimeoutError && !_uploadUrl.isEmpty() && HttpLogger::requestVerb(*job->reply()) != "HEAD") {
            qCWarning(lcTusUploadJob) << _relPath << "Encountered a timeout -> get progress for" << _uploadUrl;
            QNetworkRequest req;
            setTusVersionHeader(req);
            startRequest(new SimpleNetworkJob(_account, _davUrl, _uploadUrl.path(), "HEAD", nullptr, req, this));
            return;
        }
        _error = err;
        _errorString = job->errorString();
        Q_EMIT finished();
        return;
    }

    _offset = job->reply()->rawHeader(uploadOffset()).toLongLong();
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
