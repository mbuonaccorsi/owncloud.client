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

#include "propagateuploadtus.h"
#include "account.h"
#include "common/asserts.h"
#include "common/syncjournaldb.h"
#include "common/syncjournalfilerecord.h"
#include "common/utility.h"
#include "filesystem.h"
#include "httplogger.h"
#include "networkjobs.h"
#include "owncloudpropagator_p.h"
#include "syncengine.h"
#include "tusuploadjob.h"
#include "uploaddevice.h"

#include <QFileInfo>

#include <memory>

namespace OCC {
// be very verbose for now
Q_LOGGING_CATEGORY(lcPropagateUploadTUS, "sync.propagator.upload.tus", QtDebugMsg)


PropagateUploadFileTUS::PropagateUploadFileTUS(OwncloudPropagator *propagator, const SyncFileItemPtr &item)
    : PropagateUploadCommon(propagator, item)
{
}

void PropagateUploadFileTUS::doStartUpload()
{
    if (_transmissionChecksumHeader.isEmpty()) {
        abortWithError(SyncFileItem::SoftError, tr("Checksum computation failed"));
        return;
    }
    propagator()->reportProgress(*_item, 0);
    propagator()->_activeJobList.append(this);

    const auto info = propagator()->_journal->getUploadInfo(_item->_file);
    const bool resume = info.validate(_item->_size, _item->_modtime, _item->_checksumHeader);
    if (!resume && propagator()->_abortRequested) {
        return;
    }

    // like the other uploads, the file is opened per request and only while it is sent
    auto prepareDevice = [this](qint64 offset, qint64 chunkSize, QString *error) -> std::unique_ptr<QIODevice> {
        const QString localFileName = propagator()->fullLocalPath(_item->_file);
        // If the file is currently locked, we want to retry the sync
        // when it becomes available again.
        if (FileSystem::isFileLocked(localFileName, FileSystem::LockMode::SharedRead)) {
            Q_EMIT propagator()->seenLockedFile(localFileName, FileSystem::LockMode::SharedRead);
            *error = tr("%1 the file is currently in use").arg(localFileName);
            return nullptr;
        }
        auto device = std::make_unique<UploadDevice>(localFileName, offset, chunkSize);
        if (!device->open(QIODevice::ReadOnly)) {
            qCWarning(lcPropagateUploadTUS) << "Could not prepare upload device: " << device->errorString();

            // Soft error because this is likely caused by the user modifying his files while syncing
            *error = device->errorString();
            return nullptr;
        }
        return device;
    };

    _tusJob = new TusUploadJob(propagator()->account(), propagator()->webDavUrl(), propagator()->fullRemotePath(_item->_file), prepareDevice, _item->_size,
        _item->_modtime, _transmissionChecksumHeader, this);
    _tusJob->setHeaders(PropagateUploadCommon::headers());
    if (resume) {
        Q_ASSERT(info._url.isValid());
        _tusJob->setResumeUrl(info._url);
    }
    connect(_tusJob, &TusUploadJob::requestStarted, this, [this](AbstractNetworkJob *job) { addChildJob(job); });
    connect(_tusJob, &TusUploadJob::progress, this, [this](qint64 bytesSent, qint64) { propagator()->reportProgress(*_item, bytesSent); });
    connect(_tusJob, &TusUploadJob::offsetConfirmed, this, &PropagateUploadFileTUS::slotOffsetConfirmed);
    connect(_tusJob, &TusUploadJob::finished, this, &PropagateUploadFileTUS::slotUploadFinished);
    _tusJob->start();
}

void PropagateUploadFileTUS::recordRequest(AbstractNetworkJob *job)
{
    qCDebug(lcPropagateUploadTUS) << propagator()->fullRemotePath(_item->_file) << HttpLogger::requestVerb(*job->reply());

    _item->_httpErrorCode = job->reply()->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    _item->_responseTimeStamp = job->responseTimestamp();
    _item->_requestId = job->requestId();
}

void PropagateUploadFileTUS::slotOffsetConfirmed(qint64 offset)
{
    AbstractNetworkJob *job = _tusJob->lastRequest();
    recordRequest(job);

    propagator()->reportProgress(*_item, offset);

    _finished = offset == _item->_size;

    // Check if the file still exists
    const QString fullFilePath(propagator()->fullLocalPath(_item->_file));
    if (!FileSystem::fileExists(fullFilePath)) {
        if (!_finished) {
            _tusJob->abort();
            abortWithError(SyncFileItem::SoftError, tr("The local file was removed during sync."));
            return;
        } else {
            propagator()->_anotherSyncNeeded = true;
        }
    }

    // Check whether the file changed since discovery.
    if (FileSystem::fileChanged(QFileInfo{fullFilePath}, _item->_size, _item->_modtime)) {
        propagator()->_anotherSyncNeeded = true;
        if (!_finished) {
            _tusJob->abort();
            abortWithError(SyncFileItem::Message, fileChangedMessage());
            // FIXME:  the legacy code was retrying for a few seconds.
            //         and also checking that after the last chunk, and removed the file in case of INSTRUCTION_NEW
            return;
        }
    }
    if (!_finished) {
        // we just started the upload
        if (HttpLogger::requestVerb(*job->reply()) == QByteArrayLiteral("POST")) {
            // add the new location
            auto info = _item->toUploadInfo();
            info._url = _tusJob->uploadUrl();
            propagator()->_journal->setUploadInfo(_item->_file, info);
        }
        // the job continues with the next chunk
        if (propagator()->_abortRequested) {
            _tusJob->abort();
        }
    }
}

void PropagateUploadFileTUS::slotUploadFinished()
{
    AbstractNetworkJob *job = _tusJob->lastRequest();
    if (_tusJob->error() != QNetworkReply::NoError) {
        if (!job) {
            // nothing to classify: prepareDevice failed, the request was dropped, or its offset was invalid
            if (_tusJob->error() == QNetworkReply::ProtocolFailure) {
                // the server's offset doesn't fit the file: the next sync starts a new upload
                propagator()->_journal->setUploadInfo(_item->_file, SyncJournalDb::UploadInfo());
                propagator()->_journal->commit(QStringLiteral("Upload info"));
            }
            abortWithError(SyncFileItem::SoftError, _tusJob->errorString());
            return;
        }
        recordRequest(job);
        commonErrorHandling(job);
        return;
    }

    // ==== handling when the upload is finished:
    const QString etag = _tusJob->etag();
    const QByteArray remPerms = job->reply()->rawHeader("OC-Perm");
    if (!remPerms.isEmpty()) {
        _item->_remotePerm = RemotePermissions::fromServerString(QString::fromUtf8(remPerms));
    }

    _finished = !(etag.isEmpty() || _item->_remotePerm.isNull());
    if (!_finished) {
        // Either the ETag or the remote Permissions were not in the headers of the reply.
        // Start a PROPFIND to fetch these data from the server.
        auto check =
            new PropfindJob(propagator()->account(), propagator()->webDavUrl(), propagator()->fullRemotePath(_item->_file), PropfindJob::Depth::Zero, this);
        addChildJob(check);
        check->setProperties({ "http://owncloud.org/ns:fileid", "http://owncloud.org/ns:permissions", "getetag" });
        connect(check, &PropfindJob::directoryListingIterated, this, [this](const QString &, const QMap<QString, QString> &map) {
            _finished = true;
            _item->_remotePerm = RemotePermissions::fromServerString(map.value(QStringLiteral("permissions")));
            finalize(Utility::normalizeEtag(map.value(QStringLiteral("getetag"))), map.value(QStringLiteral("fileid")).toUtf8());
        });
        check->start();
        return;
    }
    _item->_remotePerm = RemotePermissions::fromServerString(QString::fromUtf8(job->reply()->rawHeader("Oc-Perm")));
    // the file id should only be empty for new files up- or downloaded
    finalize(etag, _tusJob->fileId());
}

void PropagateUploadFileTUS::finalize(const QString &etag, const QByteArray &fileId)
{
    OC_ASSERT(_finished);
    _item->_etag = etag;
    if (!fileId.isEmpty()) {
        if (!_item->_fileId.isEmpty() && _item->_fileId != fileId) {
            qCWarning(lcPropagateUploadTUS) << "File ID changed!" << _item->_fileId << fileId;
        }
        _item->_fileId = fileId;
    }
    propagator()->_activeJobList.removeOne(this);
    PropagateUploadCommon::finalize();
}

void PropagateUploadFileTUS::abort(PropagatorJob::AbortType abortType)
{
    abortNetworkJobs(
        abortType,
        [](AbstractNetworkJob *) {
            // TODO
            return true;
        });
}

}
