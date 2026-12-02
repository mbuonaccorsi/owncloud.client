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
#include "putfilejob.h"

#include <QCryptographicHash>
#include <QFile>
#include <QFutureWatcher>
#include <QLoggingCategory>
#include <QPointer>
#include <QPromise>
#include <QThreadPool>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <optional>

#include <fcntl.h>
#include <sys/stat.h>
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

/// Knows a job's current reply, to tell a job parked in the JobQueue (its reply finished, no
/// finishedSignal yet) from one that is streaming or not sent yet (no reply at all: never call
/// AbstractNetworkJob::reply() on such a job, it asserts).
class ReplyTracker
{
public:
    bool isParked() const { return _currentReply && _currentReply->isFinished(); }

    /// Called whenever the job has just sent a request (the first one and every JobQueue retry),
    /// before any byte of a body went out; it may abort the job.
    void setNewReplyHook(std::function<void()> hook) { _newReplyHook = std::move(hook); }

protected:
    void replyCreated(QNetworkReply *reply)
    {
        _currentReply = reply;
        // a copy: the hook may clear itself
        if (auto hook = _newReplyHook) {
            hook();
        }
    }

private:
    QPointer<QNetworkReply> _currentReply;
    std::function<void()> _newReplyHook;
};

template <typename Job>
class TrackedJob : public Job, public ReplyTracker
{
public:
    using Job::Job;

    void newReplyHook(QNetworkReply *reply) override
    {
        Job::newReplyHook(reply);
        replyCreated(reply);
    }
};

/** The upload's QFile on the extension's descriptor, cut off at the size the checksum covers.
 *
 * Opened unbuffered, so that pos() inside readData() is the file offset.
 */
class UploadFile : public QFile
{
public:
    void setLimit(qint64 limit) { _limit = limit; }
    qint64 size() const override { return std::min(QFile::size(), _limit); }

protected:
    qint64 readData(char *data, qint64 maxlen) override
    {
        const qint64 left = _limit - pos();
        if (left <= 0) {
            return 0;
        }
        return QFile::readData(data, std::min(maxlen, left));
    }

private:
    qint64 _limit = std::numeric_limits<qint64>::max();
};

/// What tells a changed source file: its size and modification time (nanoseconds).
struct SourceState
{
    qint64 size = 0;
    qint64 mtimeNs = 0;

    friend bool operator==(const SourceState &a, const SourceState &b) { return a.size == b.size && a.mtimeNs == b.mtimeNs; }
};

std::optional<SourceState> sourceStateOf(int fd)
{
    struct stat info = {};
    if (fd < 0 || ::fstat(fd, &info) != 0) {
        return std::nullopt;
    }
    return SourceState{static_cast<qint64>(info.st_size), static_cast<qint64>(info.st_mtimespec.tv_sec) * 1000000000 + info.st_mtimespec.tv_nsec};
}

using DownloadJob = TrackedJob<GETFileJob>;
using UploadJob = TrackedJob<PUTFileJob>;

/** The checksum of the first size bytes of the file behind fd, read with pread() (the descriptor's
 * offset is untouched).
 *
 * Runs on a pool thread. Null when the file can't be read or cancelled was set. A file that shrank
 * meanwhile is hashed to its end; the size check before sending catches it.
 */
QByteArray checksumOfDescriptor(int fd, CheckSums::Algorithm type, qint64 size, const std::atomic<bool> &cancelled)
{
    StreamingChecksum checksum(type);
    if (type == CheckSums::Algorithm::DUMMY_FOR_TESTS) {
        // a constant, as ComputeChecksum::computeNow() has it, without reading
        return cancelled ? QByteArray() : checksum.result();
    }
    QByteArray buffer(256 * 1024, Qt::Uninitialized);
    off_t offset = 0;
    while (!cancelled) {
        const qint64 wanted = std::min<qint64>(buffer.size(), size - offset);
        if (wanted <= 0) {
            return checksum.result();
        }
        const ssize_t n = ::pread(fd, buffer.data(), static_cast<size_t>(wanted), offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            qCWarning(lcFpTransfers) << "Could not read the file to upload:" << strerror(errno);
            return {};
        }
        if (n == 0) {
            return checksum.result();
        }
        checksum.add(buffer.constData(), n);
        offset += n;
    }
    return {};
}

/// As the classic client (PropagateUploadCommon::adjustLastJobTimeout): 3 minutes per GB for the
/// server's work after the body, at most 30 minutes, never less than the default.
std::chrono::seconds uploadTimeout(std::chrono::seconds timeout, qint64 size)
{
    using namespace std::chrono_literals;
    const auto forSize = std::chrono::duration_cast<std::chrono::seconds>(3min * (static_cast<double>(size) / 1e9));
    return std::max(timeout, std::min<std::chrono::seconds>(forSize, 30min));
}

}

struct TransferManager::Result
{
    QString etag;
    // downloads
    qint64 size = 0;
    qint64 mtime = 0;
    QByteArray checksum;
    // uploads
    QString fileId;
    int httpStatus = 0;
};

struct TransferManager::Transfer
{
    enum class Direction { Download, Upload };

    Direction direction = Direction::Download;
    quint64 serial = 0;
    QString transferId;
    QPointer<Account> account;
    QUrl davUrl;
    QString relPath;

    // downloads
    QString expectedEtag;
    DownloadCompletion downloadCompletion;
    /// owns the descriptor; outlives the job (GETFileJob doesn't own its device)
    std::unique_ptr<ChecksummingFile> file;

    // uploads
    qint64 mtime = 0;
    std::optional<QString> ifMatchEtag;
    /// If-None-Match: * (create only)
    bool ifNoneMatchAny = false;
    UploadCompletion uploadCompletion;
    /// owns the descriptor until the PUTFileJob takes it
    std::unique_ptr<UploadFile> source;
    /// the source when its checksum was taken: what is sent, checked before every (re)send
    SourceState sourceState;
    qint64 size = 0;
    CheckSums::Algorithm checksumType = CheckSums::Algorithm::NONE;
    /// the OC-Checksum header; empty: none is sent
    QByteArray checksumHeader;
    /// stops the hashing thread
    std::shared_ptr<std::atomic<bool>> hashCancelled;
    /// not parented: deleted later, as complete() may run inside its finished()
    QPointer<QFutureWatcher<QByteArray>> hashWatcher;
    /// the descriptor once the PUTFileJob owns it (its child; outlives the job's own destructor)
    QPointer<QFile> device;

    /// the running DownloadJob or UploadJob
    QPointer<AbstractNetworkJob> job;
    /// job's ReplyTracker; only valid while job is
    ReplyTracker *replyTracker = nullptr;
    /// no progress for this long (including time parked in the JobQueue) ends the transfer
    QPointer<QTimer> watchdog;
    QMetaObject::Connection authFailedConnection;

    const char *kind() const { return direction == Direction::Download ? "Download" : "Upload"; }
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

    auto download = std::make_unique<Transfer>();
    download->direction = Transfer::Direction::Download;
    download->transferId = transferId;
    download->account = account;
    download->davUrl = davUrl;
    download->relPath = relPath;
    download->expectedEtag = expectedEtag.isEmpty() ? QString() : Utility::normalizeEtag(expectedEtag);
    download->downloadCompletion = std::move(completion);
    download->file = std::move(file);
    enqueue(std::move(download));
}

void TransferManager::upload(Account *account, const QUrl &davUrl, const QString &relPath, int fd, qint64 mtime, std::optional<QString> ifMatchEtag,
    const QString &transferId, UploadCompletion completion)
{
    upload(account, davUrl, relPath, fd, mtime, std::move(ifMatchEtag), false, transferId, std::move(completion));
}

void TransferManager::upload(Account *account, const QUrl &davUrl, const QString &relPath, int fd, qint64 mtime, std::optional<QString> ifMatchEtag,
    bool ifNoneMatchAny, const QString &transferId, UploadCompletion completion)
{
    Q_ASSERT(completion);
    if (ifNoneMatchAny && ifMatchEtag && !ifMatchEtag->isEmpty()) {
        qCWarning(lcFpTransfers) << "Upload" << transferId << relPath << "asked for both If-Match and If-None-Match";
        if (fd >= 0) {
            ::close(fd);
        }
        completion({ErrorCode::CannotSynchronize, tr("The upload's conditions contradict each other"), {}}, {}, {}, 0);
        return;
    }
    auto file = std::make_unique<UploadFile>();
    QString problem;
    struct stat info = {};
    if (fd < 0) {
        problem = QStringLiteral("invalid descriptor");
    } else if (::fstat(fd, &info) != 0) {
        problem = QString::fromLocal8Bit(strerror(errno));
    } else if (!S_ISREG(info.st_mode)) {
        problem = QStringLiteral("not a regular file");
    } else if (const int flags = ::fcntl(fd, F_GETFL); flags == -1 || (flags & O_ACCMODE) == O_WRONLY) {
        problem = QStringLiteral("not readable");
    } else if (!file->open(fd, QIODevice::ReadOnly | QIODevice::Unbuffered, QFileDevice::AutoCloseHandle)) {
        problem = file->errorString();
    }
    if (!problem.isEmpty()) {
        qCWarning(lcFpTransfers) << "Upload" << transferId << relPath << "got an unusable descriptor" << fd << problem;
        if (fd >= 0) {
            ::close(fd);
        }
        completion({ErrorCode::CannotSynchronize, tr("Could not read the file to upload"), {}}, {}, {}, 0);
        return;
    }
    if (_shuttingDown) {
        file->close();
        completion({ErrorCode::Cancelled, tr("The transfer was cancelled"), {}}, {}, {}, 0);
        return;
    }

    auto upload = std::make_unique<Transfer>();
    upload->direction = Transfer::Direction::Upload;
    upload->transferId = transferId;
    upload->account = account;
    upload->davUrl = davUrl;
    upload->relPath = relPath;
    upload->mtime = mtime;
    if (ifMatchEtag && !ifMatchEtag->isEmpty()) {
        upload->ifMatchEtag = ifMatchEtag;
    }
    upload->ifNoneMatchAny = ifNoneMatchAny;
    upload->uploadCompletion = std::move(completion);
    upload->source = std::move(file);
    enqueue(std::move(upload));
}

void TransferManager::cancel(const QString &transferId)
{
    std::vector<quint64> serials;
    for (const auto *list : {&_queued, &_running}) {
        for (const auto &transfer : *list) {
            if (transfer->transferId == transferId) {
                serials.push_back(transfer->serial);
            }
        }
    }
    QPointer<TransferManager> self(this);
    for (const auto serial : serials) {
        if (!self) {
            return;
        }
        if (auto transfer = find(serial)) {
            qCInfo(lcFpTransfers) << "Cancelling" << transferId << transfer->relPath;
            complete(transfer, {ErrorCode::Cancelled, tr("The transfer was cancelled"), {}});
        }
    }
}

void TransferManager::abortAll(const Error &error)
{
    // queued first, so that completing a running one doesn't start them
    std::vector<quint64> serials;
    for (const auto *list : {&_queued, &_running}) {
        for (const auto &transfer : *list) {
            serials.push_back(transfer->serial);
        }
    }
    QPointer<TransferManager> self(this);
    for (const auto serial : serials) {
        if (!self) {
            return;
        }
        if (auto transfer = find(serial)) {
            complete(transfer, error);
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

TransferManager::Transfer *TransferManager::find(quint64 serial) const
{
    for (const auto *list : {&_queued, &_running}) {
        for (const auto &transfer : *list) {
            if (transfer->serial == serial) {
                return transfer.get();
            }
        }
    }
    return nullptr;
}

void TransferManager::enqueue(std::unique_ptr<Transfer> transfer)
{
    transfer->serial = ++nextSerial;
    _queued.push_back(std::move(transfer));
    startQueued();
}

void TransferManager::startQueued()
{
    QPointer<TransferManager> self(this);
    while (self && !_shuttingDown && runningCount() < _maxConcurrent && !_queued.empty()) {
        auto transfer = std::move(_queued.front());
        _queued.erase(_queued.begin());
        start(std::move(transfer));
    }
}

void TransferManager::start(std::unique_ptr<Transfer> owned)
{
    Transfer *transfer = owned.get();
    _running.push_back(std::move(owned));

    if (!transfer->account) {
        complete(transfer, {ErrorCode::ServerUnreachable, tr("The account was deleted before the transfer could start"), {}});
        return;
    }
    if (transfer->direction == Transfer::Direction::Download) {
        startDownload(transfer);
    } else {
        startUpload(transfer);
    }
}

void TransferManager::startDownload(Transfer *download)
{
    qCInfo(lcFpTransfers) << "Downloading" << download->transferId << download->relPath;
    // not parented to us: a completion may destroy us while the job is inside its own signal
    auto job = new DownloadJob(download->account, download->davUrl, download->relPath, download->file.get(), {}, download->expectedEtag, 0);
    job->setTimeout(_timeout);
    download->job = job;
    download->replyTracker = job;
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
    watchJob(download, _timeout);

    job->start();
}

void TransferManager::startUpload(Transfer *upload)
{
    // what is hashed and sent: the file as it is now
    const auto state = sourceStateOf(upload->source->handle());
    if (!state) {
        qCWarning(lcFpTransfers) << "Upload" << upload->transferId << "could not stat its descriptor:" << strerror(errno);
        complete(upload, {ErrorCode::CannotSynchronize, tr("Could not read the file to upload"), {}});
        return;
    }
    upload->sourceState = *state;
    upload->size = state->size;
    upload->source->setLimit(state->size);

    upload->checksumType = upload->account->capabilities().uploadChecksumType();
    if (!uploadChecksumEnabled() || !StreamingChecksum::supports(upload->checksumType)) {
        if (uploadChecksumEnabled()) {
            qCWarning(lcFpTransfers) << "Upload" << upload->transferId << "sends no checksum: unsupported type" << upload->checksumType;
        }
        startPut(upload);
        return;
    }

    // a duplicate for the thread, which closes it itself: complete() closes ours at once and
    // never waits for the thread, and a descriptor number must never be closed while in use
    const int threadFd = ::dup(upload->source->handle());
    if (threadFd < 0) {
        qCWarning(lcFpTransfers) << "Upload" << upload->transferId << "could not duplicate its descriptor:" << strerror(errno);
        complete(upload, {ErrorCode::CannotSynchronize, tr("Could not read the file to upload"), {}});
        return;
    }
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    upload->hashCancelled = cancelled;
    auto promise = std::make_shared<QPromise<QByteArray>>();
    promise->start();
    auto watcher = new QFutureWatcher<QByteArray>;
    upload->hashWatcher = watcher;
    // upload stays valid while connected: complete() disconnects before destroying it
    connect(watcher, &QFutureWatcherBase::finished, this, [this, upload] { onHashed(upload); });
    // finished() is posted, never emitted from here
    watcher->setFuture(promise->future());
    QThreadPool::globalInstance()->start([promise, threadFd, type = upload->checksumType, size = upload->size, cancelled] {
        promise->addResult(checksumOfDescriptor(threadFd, type, size, *cancelled));
        ::close(threadFd);
        promise->finish();
    });
}

void TransferManager::onHashed(Transfer *upload)
{
    QPointer<QFutureWatcher<QByteArray>> watcher = upload->hashWatcher;
    Q_ASSERT(watcher);
    const auto future = watcher->future();
    const QByteArray checksum = future.resultCount() > 0 ? future.result() : QByteArray();
    upload->hashWatcher.clear();
    upload->hashCancelled.reset();
    // we are inside its finished()
    watcher->disconnect(this);
    watcher->deleteLater();

    if (checksum.isNull()) {
        complete(upload, {ErrorCode::CannotSynchronize, tr("Could not read the file to upload"), {}});
        return;
    }
    upload->checksumHeader = ChecksumHeader(upload->checksumType, checksum).makeChecksumHeader();
    startPut(upload);
}

void TransferManager::startPut(Transfer *upload)
{
    if (!upload->account) {
        complete(upload, {ErrorCode::ServerUnreachable, tr("The account was deleted before the transfer could start"), {}});
        return;
    }
    if (!sourceUnchanged(upload, upload->source->handle())) {
        return;
    }
    // the whole file, whatever the descriptor's offset
    if (!upload->source->seek(0)) {
        complete(upload, {ErrorCode::CannotSynchronize, tr("Could not read the file to upload: %1").arg(upload->source->errorString()), {}});
        return;
    }

    // as PropagateUploadCommon::headers()
    QMap<QByteArray, QByteArray> headers;
    headers[QByteArrayLiteral("Content-Type")] = QByteArrayLiteral("application/octet-stream");
    if (upload->mtime > 0) {
        headers[QByteArrayLiteral("X-OC-Mtime")] = QByteArray::number(upload->mtime);
    }
    if (upload->ifMatchEtag) {
        const QString etag = Utility::normalizeEtag(*upload->ifMatchEtag);
        // quoted, as the server sends its etags
        headers[QByteArrayLiteral("If-Match")] = etag == QLatin1String("*") ? QByteArrayLiteral("*") : QStringLiteral("\"%1\"").arg(etag).toUtf8();
    }
    if (upload->ifNoneMatchAny) {
        // only if nothing has the name: never overwrites
        headers[QByteArrayLiteral("If-None-Match")] = QByteArrayLiteral("*");
    }
    if (!upload->checksumHeader.isEmpty()) {
        headers[checkSumHeaderC] = upload->checksumHeader;
    }
    // the size the checksum covers; UploadFile sends no more
    headers[QByteArrayLiteral("Content-Length")] = QByteArray::number(upload->size);
    headers[QByteArrayLiteral("OC-Total-Length")] = QByteArray::number(upload->size);

    qCInfo(lcFpTransfers) << "Uploading" << upload->transferId << upload->relPath << upload->size << "bytes" << upload->checksumHeader;
    QPointer<QFile> device = upload->source.get();
    const auto timeout = uploadTimeout(_timeout, upload->size);
    // not parented to us: a completion may destroy us while the job is inside its own signal;
    // the job owns the device (and so the descriptor) from here on
    auto job = new UploadJob(upload->account, upload->davUrl, upload->relPath, std::unique_ptr<QIODevice>(upload->source.release()), headers);
    job->setTimeout(timeout);
    upload->job = job;
    upload->replyTracker = job;
    upload->device = device;
    // a request parked for a credential refresh is resent later: by then the file may have
    // changed, and the checksum header would not match the body
    job->setNewReplyHook([this, upload, job] {
        const JobCallbackScope scope(this, job);
        if (upload->device) {
            sourceUnchanged(upload, upload->device->handle());
        }
    });

    // upload stays valid while connected: complete() disconnects before destroying it
    connect(job, &PUTFileJob::finishedSignal, this, [this, upload, job] {
        const JobCallbackScope scope(this, job);
        onUploadFinished(upload);
    });
    connect(job, &PUTFileJob::uploadProgress, this, [this, upload, job](qint64 done, qint64 total) {
        const JobCallbackScope scope(this, job);
        if (upload->watchdog) {
            upload->watchdog->start();
        }
        Q_EMIT progress(upload->transferId, done, total);
    });
    watchJob(upload, timeout);

    job->start();
}

bool TransferManager::sourceUnchanged(Transfer *upload, int fd)
{
    const auto state = sourceStateOf(fd);
    if (state && *state == upload->sourceState) {
        return true;
    }
    qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "changed since its checksum was taken:" << upload->sourceState.size
                             << "bytes, now" << (state ? state->size : -1);
    // retryable: the system issues the write again with the new content
    complete(upload, {ErrorCode::CannotSynchronize, tr("The file changed while it was being uploaded"), {}});
    return false;
}

void TransferManager::watchJob(Transfer *transfer, std::chrono::seconds timeout)
{
    AbstractNetworkJob *job = transfer->job;
    Q_ASSERT(job);

    // AbstractNetworkJob deletes itself without finishedSignal when the account is gone mid-way
    // or when aborted before it was ever sent (queued for credentials, then JobQueue::clear())
    connect(job, &QObject::destroyed, this, [this, transfer, job] {
        const JobCallbackScope scope(this, job);
        transfer->job.clear();
        if (credentialsPending(transfer->account)) {
            complete(transfer, {ErrorCode::NotAuthenticated, tr("The transfer is waiting for credentials"), {}});
        } else {
            complete(transfer, {ErrorCode::ServerUnreachable, tr("The transfer was interrupted"), {}});
        }
    });

    // A job parked in the JobQueue for a credential refresh emits nothing until the refresh ends,
    // and nothing at all when JobQueue::clear() drops it: never rely on the job finishing.
    if (auto credentials = transfer->account->credentials()) {
        // Emitted for every failed refresh attempt, also a transient one that schedules another
        // (Credentials::handleRefreshError), after Account has run JobQueue::clear(): only a job
        // parked for the refresh is dead now. A streaming one carries on; one queued before it was
        // sent is deleted by JobQueue::clear() and ends in the destroyed() handler.
        transfer->authFailedConnection = connect(credentials, &AbstractCredentials::authenticationFailed, this, [this, transfer] {
            // may be emitted from inside any network job's slotFinished: delete no job at once
            const JobCallbackScope scope(this, nullptr);
            if (!transfer->job || !transfer->replyTracker->isParked()) {
                return;
            }
            const auto credentials = transfer->account ? transfer->account->credentials() : nullptr;
            if (credentials && credentials->ready()) {
                // a transient refresh failure, another refresh is scheduled
                complete(transfer, {ErrorCode::ServerUnreachable, tr("The credentials could not be refreshed"), {}});
            } else {
                // signed out (Credentials::finishFailedRefresh forgets the credentials first)
                complete(transfer, {ErrorCode::NotAuthenticated, tr("The credentials were rejected"), {}});
            }
        });
    }
    transfer->watchdog = new QTimer;
    transfer->watchdog->setSingleShot(true);
    transfer->watchdog->setInterval(watchdogInterval(timeout));
    connect(transfer->watchdog, &QTimer::timeout, this, [this, transfer] {
        qCWarning(lcFpTransfers) << transfer->kind() << transfer->transferId << transfer->relPath << "made no progress for"
                                 << transfer->watchdog->interval() << "ms";
        if (credentialsPending(transfer->account)) {
            complete(transfer, {ErrorCode::NotAuthenticated, tr("The transfer is waiting for credentials"), {}});
        } else {
            complete(transfer, {ErrorCode::ServerUnreachable, tr("Connection timed out"), {}});
        }
    });
    transfer->watchdog->start();
}

void TransferManager::onDownloadFinished(Transfer *download)
{
    auto *job = static_cast<GETFileJob *>(download->job.data());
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
    Result result;
    result.etag = job->etag();
    result.size = file->written();
    result.mtime = static_cast<qint64>(job->lastModified());
    result.checksum = file->expectedHeader();
    complete(download, {}, result);
}

void TransferManager::onUploadFinished(Transfer *upload)
{
    auto *job = static_cast<PUTFileJob *>(upload->job.data());
    Q_ASSERT(job);

    QNetworkReply *reply = job->reply();
    Result result;
    result.httpStatus = job->httpStatusCode();
    const int httpStatus = result.httpStatus;

    if (reply->error() != QNetworkReply::NoError) {
        Error error;
        const QString message = httpStatus >= 400 ? job->errorStringParsingBody() : job->errorString();
        if (httpStatus == 409) {
            // the parent is gone (plan §4.7 row 5)
            error = {ErrorCode::NoSuchItem, message, {}};
        } else {
            error = errorForFailedRequest(reply->error(), httpStatus, job->timedOut(), message);
        }
        qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "failed:" << httpStatus << error.message;
        complete(upload, error, result);
        return;
    }

    // NoError is not success: the AccessManager doesn't follow redirects
    if (httpStatus / 100 != 2) {
        const Error error = errorForFailedRequest(QNetworkReply::NoError, httpStatus, false,
            tr("Unexpected reply %1 from the server (Location: %2)").arg(QString::number(httpStatus), QString::fromUtf8(reply->rawHeader("Location"))));
        qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "failed:" << error.message;
        complete(upload, error, result);
        return;
    }

    // as getEtagFromReply() (owncloudpropagator_p.h)
    QByteArray rawEtag = reply->rawHeader("OC-ETag");
    if (rawEtag.isEmpty()) {
        rawEtag = reply->rawHeader("ETag");
    }
    const QString etag = Utility::normalizeEtag(QString::fromUtf8(rawEtag));
    if (etag.isEmpty()) {
        qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "got no etag with" << httpStatus;
        complete(upload, {ErrorCode::CannotSynchronize, tr("No E-Tag received from server, check Proxy/Gateway"), {}}, result);
        return;
    }

    qCInfo(lcFpTransfers) << "Uploaded" << upload->transferId << upload->relPath << upload->size << "bytes";
    result.etag = etag;
    result.fileId = QString::fromUtf8(reply->rawHeader("OC-FileId"));
    complete(upload, {}, result);
}

void TransferManager::complete(Transfer *transfer, const Error &error)
{
    complete(transfer, error, Result());
}

void TransferManager::complete(Transfer *transfer, const Error &error, const Result &result)
{
    std::unique_ptr<Transfer> owned;
    for (auto *list : {&_queued, &_running}) {
        auto it = std::find_if(list->begin(), list->end(), [transfer](const auto &t) { return t.get() == transfer; });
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
    if (owned->hashWatcher) {
        // the thread stops at its next read and closes its own duplicate
        *owned->hashCancelled = true;
        owned->hashWatcher->disconnect(this);
        owned->hashWatcher->deleteLater();
    }

    QPointer<AbstractNetworkJob> job = owned->job;
    if (job) {
        if (owned->replyTracker) {
            owned->replyTracker->setNewReplyHook({});
        }
        job->disconnect(this);
        // a running request finishes synchronously (GETFileJob may still write its tail into the
        // file); a reply that already finished, e.g. a 401 parked in the JobQueue, ignores this
        job->abort();
    }
    // closes the descriptor
    if (owned->file) {
        owned->file->close();
    }
    if (owned->source) {
        owned->source->close();
        owned->source.reset();
    }
    if (owned->device) {
        // the PUTFileJob's (also from its destroyed(): its children go after)
        owned->device->close();
    }
    if (job) {
        if (owned->file) {
            // GETFileJob doesn't own its device: keep the (closed) file alive for as long as the job,
            // which a JobQueue retry could still make write into it
            owned->file.release()->setParent(job);
        }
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

    auto downloadCompletion = std::move(owned->downloadCompletion);
    auto uploadCompletion = std::move(owned->uploadCompletion);
    owned.reset();

    // the completion may start transfers, cancel others, or destroy us
    QPointer<TransferManager> self(this);
    if (downloadCompletion) {
        downloadCompletion(error, result.etag, result.size, result.mtime, result.checksum);
    } else {
        uploadCompletion(error, result.etag, result.fileId, result.httpStatus);
    }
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
