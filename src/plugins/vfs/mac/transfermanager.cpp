// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "transfermanager.h"

#include "remotelisting.h"

#include "abstractnetworkjob.h"
#include "account.h"
#include "common/checksums.h"
#include "common/utility.h"
#include "creds/abstractcredentials.h"
#include "propagatedownload.h"
#include "propagatorjobs.h"

#include <QCryptographicHash>
#include <QFile>
#include <QLoggingCategory>
#include <QPointer>
#include <QTimer>

#include <algorithm>
#include <optional>

#include <unistd.h>

using namespace OCC;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcFpTransfers, "plugins.vfs.mac.transfers", QtInfoMsg)

namespace {

/** A checksum fed incrementally, for the algorithms of CheckSums::Algorithm.
 *
 * ComputeChecksum and ValidateChecksumHeader read a device back; the descriptor from the
 * extension may be write-only, so the download is hashed while it is written instead.
 * Results are formatted like ComputeChecksum::computeNow().
 */
class StreamingChecksum
{
public:
    explicit StreamingChecksum(CheckSums::Algorithm type)
        : _type(type)
    {
        switch (type) {
        case CheckSums::Algorithm::SHA3_256:
        case CheckSums::Algorithm::SHA256:
        case CheckSums::Algorithm::SHA1:
        case CheckSums::Algorithm::MD5:
            _hash = std::make_unique<QCryptographicHash>(static_cast<QCryptographicHash::Algorithm>(type));
            break;
        default:
            break;
        }
    }

    static bool supports(CheckSums::Algorithm type)
    {
        switch (type) {
        case CheckSums::Algorithm::SHA3_256:
        case CheckSums::Algorithm::SHA256:
        case CheckSums::Algorithm::SHA1:
        case CheckSums::Algorithm::MD5:
        case CheckSums::Algorithm::ADLER32:
        case CheckSums::Algorithm::DUMMY_FOR_TESTS:
            return true;
        case CheckSums::Algorithm::NONE:
        case CheckSums::Algorithm::PARSE_ERROR:
            break;
        }
        return false;
    }

    void add(const char *data, qint64 len)
    {
        if (_hash) {
            _hash->addData(QByteArrayView(data, len));
        } else if (_type == CheckSums::Algorithm::ADLER32) {
            // zlib's adler32(), which libsync links privately
            constexpr quint32 mod = 65521;
            constexpr qint64 nmax = 5552; // the most bytes before b can overflow
            quint32 a = _adler & 0xffff;
            quint32 b = _adler >> 16;
            while (len > 0) {
                qint64 n = std::min(len, nmax);
                len -= n;
                while (n-- > 0) {
                    a += static_cast<unsigned char>(*data++);
                    b += a;
                }
                a %= mod;
                b %= mod;
            }
            _adler = (b << 16) | a;
        }
    }

    QByteArray result() const
    {
        switch (_type) {
        case CheckSums::Algorithm::ADLER32:
            return QByteArray::number(_adler, 16);
        case CheckSums::Algorithm::DUMMY_FOR_TESTS:
            return QByteArrayLiteral("0x1");
        default:
            return _hash ? _hash->result().toHex() : QByteArray();
        }
    }

private:
    CheckSums::Algorithm _type;
    std::unique_ptr<QCryptographicHash> _hash;
    quint32 _adler = 1;
};

/** The QFile on the extension's descriptor; hashes what is written with the reply's checksum type.
 *
 * The expected header comes from the reply, which GETFileJob has seen before its first write.
 */
class ChecksummingFile : public QFile
{
public:
    void setExpectedHeaderSource(std::function<QByteArray()> source) { _source = std::move(source); }

    /// Reads the expected header from the source, once. Called before the first write, or at the end.
    void resolve()
    {
        if (_resolved) {
            return;
        }
        _resolved = true;
        _expectedHeader = _source ? _source() : QByteArray();
        if (_expectedHeader.isEmpty()) {
            return;
        }
        _expected = ChecksumHeader::parseChecksumHeader(_expectedHeader);
        if (!_expected.isValid()) {
            _failure = _expected.error().isEmpty()
                ? QCoreApplication::translate("ChecksumHeader", "The checksum header is malformed: %1").arg(QString::fromUtf8(_expectedHeader))
                : _expected.error();
        } else if (!StreamingChecksum::supports(_expected.type())) {
            _failure = QCoreApplication::translate("ChecksumHeader", "The checksum header contained an unknown checksum type '%1'")
                           .arg(CheckSums::toQString(_expected.type()));
        } else {
            _checksum.emplace(_expected.type());
        }
    }

    QByteArray expectedHeader() const { return _expectedHeader; }
    qint64 written() const { return _written; }

    /// After resolve(): the validation failure, as ValidateChecksumHeader words it, or nullopt.
    std::optional<QString> validationFailure() const
    {
        if (_failure) {
            return _failure;
        }
        if (_checksum) {
            const QByteArray actual = _checksum->result();
            if (actual != _expected.checksum()) {
                return QCoreApplication::translate("OCC::ValidateChecksumHeader", "The downloaded file does not match the checksum, it will be resumed. '%1' != '%2'")
                    .arg(QString::fromUtf8(_expected.checksum()), QString::fromUtf8(actual));
            }
        }
        return std::nullopt;
    }

protected:
    qint64 writeData(const char *data, qint64 len) override
    {
        resolve();
        const qint64 written = QFile::writeData(data, len);
        if (written > 0) {
            _written += written;
            if (_checksum) {
                _checksum->add(data, written);
            }
        }
        return written;
    }

private:
    std::function<QByteArray()> _source;
    bool _resolved = false;
    QByteArray _expectedHeader;
    ChecksumHeader _expected;
    std::optional<StreamingChecksum> _checksum;
    std::optional<QString> _failure;
    qint64 _written = 0;
};

}

namespace {

/// A GETFileJob that knows its current reply, to tell a job parked in the JobQueue (its reply
/// finished, no finishedSignal yet) from one that is streaming or not sent yet.
class DownloadJob : public GETFileJob
{
public:
    using GETFileJob::GETFileJob;

    void newReplyHook(QNetworkReply *reply) override
    {
        GETFileJob::newReplyHook(reply);
        _currentReply = reply;
    }

    bool isParked() const { return _currentReply && _currentReply->isFinished(); }

private:
    QPointer<QNetworkReply> _currentReply;
};

}

struct TransferManager::Download
{
    quint64 serial = 0;
    QString transferId;
    QPointer<Account> account;
    QUrl davUrl;
    QString relPath;
    QString expectedEtag;
    DownloadCompletion completion;
    /// owns the descriptor; outlives the job (GETFileJob doesn't own its device)
    std::unique_ptr<ChecksummingFile> file;
    QPointer<DownloadJob> job;
    /// no progress for this long (including time parked in the JobQueue) ends the download
    QPointer<QTimer> watchdog;
    QMetaObject::Connection authFailedConnection;
};

namespace {
quint64 nextSerial = 0;
}

TransferManager::TransferManager(QObject *parent)
    : QObject(parent)
    , _timeout(AbstractNetworkJob::httpTimeout)
{
}

TransferManager::~TransferManager()
{
    _shuttingDown = true;
    abortAll({ErrorCode::Cancelled, tr("The transfer was cancelled"), {}});
}

void TransferManager::download(Account *account, const QUrl &davUrl, const QString &relPath, int fd, const QString &expectedEtag,
    const QString &transferId, DownloadCompletion completion)
{
    Q_ASSERT(completion);
    auto file = std::make_unique<ChecksummingFile>();
    if (fd < 0 || !file->open(fd, QIODevice::WriteOnly, QFileDevice::AutoCloseHandle)) {
        qCWarning(lcFpTransfers) << "Download" << transferId << relPath << "got an unusable descriptor" << fd << file->errorString();
        if (fd >= 0) {
            ::close(fd);
        }
        completion({ErrorCode::CannotSynchronize, tr("Could not write the downloaded file"), {}}, {}, 0, 0, {});
        return;
    }
    if (_shuttingDown) {
        file->close();
        completion({ErrorCode::Cancelled, tr("The transfer was cancelled"), {}}, {}, 0, 0, {});
        return;
    }

    auto download = std::make_unique<Download>();
    download->serial = ++nextSerial;
    download->transferId = transferId;
    download->account = account;
    download->davUrl = davUrl;
    download->relPath = relPath;
    download->expectedEtag = expectedEtag.isEmpty() ? QString() : Utility::normalizeEtag(expectedEtag);
    download->completion = std::move(completion);
    download->file = std::move(file);
    _queued.push_back(std::move(download));
    startQueued();
}

void TransferManager::cancel(const QString &transferId)
{
    std::vector<quint64> serials;
    for (const auto *list : {&_queued, &_running}) {
        for (const auto &download : *list) {
            if (download->transferId == transferId) {
                serials.push_back(download->serial);
            }
        }
    }
    QPointer<TransferManager> self(this);
    for (const auto serial : serials) {
        if (!self) {
            return;
        }
        if (auto download = find(serial)) {
            qCInfo(lcFpTransfers) << "Cancelling" << transferId << download->relPath;
            complete(download, {ErrorCode::Cancelled, tr("The transfer was cancelled"), {}});
        }
    }
}

void TransferManager::abortAll(const Error &error)
{
    // queued first, so that completing a running one doesn't start them
    std::vector<quint64> serials;
    for (const auto *list : {&_queued, &_running}) {
        for (const auto &download : *list) {
            serials.push_back(download->serial);
        }
    }
    QPointer<TransferManager> self(this);
    for (const auto serial : serials) {
        if (!self) {
            return;
        }
        if (auto download = find(serial)) {
            complete(download, error);
        }
    }
}

void TransferManager::setMaxConcurrent(int max)
{
    _maxConcurrent = std::max(1, max);
    startQueued();
}

void TransferManager::setTimeout(std::chrono::seconds timeout)
{
    _timeout = timeout;
}

TransferManager::Download *TransferManager::find(quint64 serial) const
{
    for (const auto *list : {&_queued, &_running}) {
        for (const auto &download : *list) {
            if (download->serial == serial) {
                return download.get();
            }
        }
    }
    return nullptr;
}

void TransferManager::startQueued()
{
    QPointer<TransferManager> self(this);
    while (self && !_shuttingDown && runningCount() < _maxConcurrent && !_queued.empty()) {
        auto download = std::move(_queued.front());
        _queued.erase(_queued.begin());
        start(std::move(download));
    }
}

void TransferManager::start(std::unique_ptr<Download> owned)
{
    Download *download = owned.get();
    _running.push_back(std::move(owned));

    if (!download->account) {
        complete(download, {ErrorCode::ServerUnreachable, tr("The account was deleted before the download could start"), {}});
        return;
    }

    qCInfo(lcFpTransfers) << "Downloading" << download->transferId << download->relPath;
    // not parented to us: a completion may destroy us while the job is inside its own signal
    auto job = new DownloadJob(download->account, download->davUrl, download->relPath, download->file.get(), {}, download->expectedEtag, 0);
    job->setTimeout(_timeout);
    download->job = job;
    download->file->setExpectedHeaderSource([job = QPointer<GETFileJob>(job)] {
        if (!job) {
            return QByteArray();
        }
        // as propagatedownload.cpp: OC-Checksum (the best one), else Content-MD5
        auto reply = job->reply();
        QByteArray header = findBestChecksum(reply->rawHeader(checkSumHeaderC));
        const QByteArray contentMd5 = reply->rawHeader(contentMd5HeaderC);
        if (header.isEmpty() && !contentMd5.isEmpty()) {
            header = "MD5:" + contentMd5;
        }
        return header;
    });

    // download stays valid while connected: complete() disconnects before destroying it
    connect(job, &GETFileJob::finishedSignal, this, [this, download, job] {
        const JobCallbackScope scope(this, job);
        onDownloadFinished(download);
    });
    connect(job, &GETFileJob::downloadProgress, this, [this, download, job](qint64 done, qint64 total) {
        const JobCallbackScope scope(this, job);
        if (download->watchdog) {
            download->watchdog->start();
        }
        Q_EMIT progress(download->transferId, done, total);
    });
    // AbstractNetworkJob deletes itself without finishedSignal when the account is gone mid-way
    // or when aborted before it was ever sent (queued for credentials, then JobQueue::clear())
    connect(job, &QObject::destroyed, this, [this, download, job] {
        const JobCallbackScope scope(this, job);
        download->job.clear();
        if (credentialsPending(download->account)) {
            complete(download, {ErrorCode::NotAuthenticated, tr("The download is waiting for credentials"), {}});
        } else {
            complete(download, {ErrorCode::ServerUnreachable, tr("The download was interrupted"), {}});
        }
    });

    // A job parked in the JobQueue for a credential refresh emits nothing until the refresh ends,
    // and nothing at all when JobQueue::clear() drops it: never rely on the job finishing.
    if (auto credentials = download->account->credentials()) {
        // Emitted for every failed refresh attempt, also a transient one that schedules another
        // (Credentials::handleRefreshError), after Account has run JobQueue::clear(): only a job
        // parked for the refresh is dead now. A streaming one carries on; one queued before it was
        // sent is deleted by JobQueue::clear() and ends in the destroyed() handler.
        download->authFailedConnection = connect(credentials, &AbstractCredentials::authenticationFailed, this, [this, download] {
            // may be emitted from inside any network job's slotFinished: delete no job at once
            const JobCallbackScope scope(this, nullptr);
            if (!download->job || !download->job->isParked()) {
                return;
            }
            const auto credentials = download->account ? download->account->credentials() : nullptr;
            if (credentials && credentials->ready()) {
                // a transient refresh failure, another refresh is scheduled
                complete(download, {ErrorCode::ServerUnreachable, tr("The credentials could not be refreshed"), {}});
            } else {
                // signed out (Credentials::finishFailedRefresh forgets the credentials first)
                complete(download, {ErrorCode::NotAuthenticated, tr("The credentials were rejected"), {}});
            }
        });
    }
    download->watchdog = new QTimer;
    download->watchdog->setSingleShot(true);
    download->watchdog->setInterval(watchdogInterval(_timeout));
    connect(download->watchdog, &QTimer::timeout, this, [this, download] {
        qCWarning(lcFpTransfers) << "Download" << download->transferId << download->relPath << "made no progress for"
                                 << download->watchdog->interval() << "ms";
        if (credentialsPending(download->account)) {
            complete(download, {ErrorCode::NotAuthenticated, tr("The download is waiting for credentials"), {}});
        } else {
            complete(download, {ErrorCode::ServerUnreachable, tr("Connection timed out"), {}});
        }
    });
    download->watchdog->start();

    job->start();
}

void TransferManager::onDownloadFinished(Download *download)
{
    GETFileJob *job = download->job;
    Q_ASSERT(job);

    QNetworkReply *reply = job->reply();
    const int httpStatus = job->httpStatusCode();

    if (reply->error() != QNetworkReply::NoError) {
        Error error;
        if (job->aborted()) {
            // GETFileJob aborted itself (complete() disconnects before our own aborts): no etag,
            // etag ≠ expectedEtag, unexpected length or range, or a local write failure
            if (!download->expectedEtag.isEmpty() && !job->etag().isEmpty() && job->etag() != download->expectedEtag) {
                error = {ErrorCode::VersionConflict, tr("The file changed on the server"), {}};
            } else {
                error = {ErrorCode::CannotSynchronize, job->errorString(), {}};
            }
        } else {
            error = errorForFailedRequest(reply->error(), httpStatus, job->timedOut(), httpStatus >= 400 ? job->errorStringParsingBody() : job->errorString());
        }
        qCWarning(lcFpTransfers) << "Download" << download->transferId << download->relPath << "failed:" << httpStatus << error.message;
        complete(download, error);
        return;
    }

    // NoError is not success: the AccessManager doesn't follow redirects, and GETFileJob writes
    // nothing for a 3xx
    if (httpStatus / 100 != 2) {
        const Error error = errorForFailedRequest(QNetworkReply::NoError, httpStatus, false,
            tr("Unexpected reply %1 from the server (Location: %2)").arg(QString::number(httpStatus), QString::fromUtf8(reply->rawHeader("Location"))));
        qCWarning(lcFpTransfers) << "Download" << download->transferId << download->relPath << "failed:" << error.message;
        complete(download, error);
        return;
    }
    if (job->etag().isEmpty()) {
        complete(download, {ErrorCode::CannotSynchronize, tr("No E-Tag received from server, check Proxy/Gateway"), {}});
        return;
    }

    auto *file = download->file.get();
    // no write happened for an empty body: the expected checksum is still to be read
    file->resolve();
    if (!file->flush()) {
        complete(download, {ErrorCode::CannotSynchronize, tr("Could not write the downloaded file: %1").arg(file->errorString()), {}});
        return;
    }

    // as propagatedownload.cpp: a truncated body behind a broken proxy can still be a 200
    bool hasSizeHeader = true;
    const qint64 bodySize = reply->rawHeader("Content-Length").toLongLong(&hasSizeHeader);
    // Qt keeps the compressed Content-Length of transparently decompressed HTTP/2 replies (QTBUG-73364)
    const auto contentEncoding = reply->rawHeader("content-encoding").toLower();
    if (reply->attribute(QNetworkRequest::Http2WasUsedAttribute).toBool() && (contentEncoding == "gzip" || contentEncoding == "deflate")) {
        hasSizeHeader = false;
    }
    if (hasSizeHeader && bodySize != file->written()) {
        qCWarning(lcFpTransfers) << "Download" << download->transferId << "got" << file->written() << "bytes of" << bodySize;
        complete(download, {ErrorCode::CannotSynchronize, tr("The file could not be downloaded completely."), {}});
        return;
    }

    if (const auto failure = file->validationFailure()) {
        qCWarning(lcFpTransfers) << "Download" << download->transferId << download->relPath << "checksum validation failed:" << *failure;
        complete(download, {ErrorCode::CannotSynchronize, *failure, {}});
        return;
    }

    qCInfo(lcFpTransfers) << "Downloaded" << download->transferId << download->relPath << file->written() << "bytes";
    complete(download, {}, job->etag(), file->written(), static_cast<qint64>(job->lastModified()), file->expectedHeader());
}

void TransferManager::complete(Download *download, const Error &error, const QString &etag, qint64 size, qint64 mtime, const QByteArray &checksum)
{
    std::unique_ptr<Download> owned;
    for (auto *list : {&_queued, &_running}) {
        auto it = std::find_if(list->begin(), list->end(), [download](const auto &d) { return d.get() == download; });
        if (it != list->end()) {
            owned = std::move(*it);
            list->erase(it);
            break;
        }
    }
    if (!owned) {
        // completed already
        return;
    }

    disconnect(owned->authFailedConnection);
    if (owned->watchdog) {
        // we may be inside its timeout()
        owned->watchdog->disconnect(this);
        owned->watchdog->stop();
        owned->watchdog->deleteLater();
    }

    QPointer<DownloadJob> job = owned->job;
    if (job) {
        job->disconnect(this);
        // a running request finishes synchronously (GETFileJob may still write its tail into the
        // file); a reply that already finished, e.g. a 401 parked in the JobQueue, ignores this
        job->abort();
    }
    // closes the descriptor
    owned->file->close();
    if (job) {
        // GETFileJob doesn't own its device: keep the (closed) file alive for as long as the job,
        // which a JobQueue retry could still make write into it
        owned->file.release()->setParent(job);
        const bool emitting = std::find(_emittingJobs.cbegin(), _emittingJobs.cend(), job.data()) != _emittingJobs.cend()
            || std::find(_emittingJobs.cbegin(), _emittingJobs.cend(), nullptr) != _emittingJobs.cend();
        if (emitting) {
            // inside this job's own signal (or one of unknown origin): deleting it there is a use after free
            job->deleteLater();
        } else {
            // at once, so that a parked job is gone from the JobQueue before it can be retried
            delete job.data();
        }
    } else {
        owned->file.reset();
    }

    auto completion = std::move(owned->completion);
    owned.reset();

    // the completion may start transfers, cancel others, or destroy us
    QPointer<TransferManager> self(this);
    completion(error, etag, size, mtime, checksum);
    if (self) {
        startQueued();
    }
}

TransferManager::JobCallbackScope::JobCallbackScope(TransferManager *manager, const QObject *job)
    : _manager(manager)
{
    manager->_emittingJobs.push_back(job);
}

TransferManager::JobCallbackScope::~JobCallbackScope()
{
    // the callback may have destroyed the manager
    if (_manager) {
        _manager->_emittingJobs.pop_back();
    }
}
