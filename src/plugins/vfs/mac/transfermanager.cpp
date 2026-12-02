// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "transfermanager.h"

#include "itemstore.h"
#include "remotelisting.h"

#include "abstractnetworkjob.h"
#include "account.h"
#include "capabilities.h"
#include "common/checksums.h"
#include "common/utility.h"
#include "creds/abstractcredentials.h"
#include "httplogger.h"
#include "networkjobs.h"
#include "propagatedownload.h"
#include "propagatorjobs.h"
#include "putfilejob.h"
#include "tusuploadjob.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QFutureWatcher>
#include <QLocale>
#include <QLoggingCategory>
#include <QPointer>
#include <QPromise>
#include <QThreadPool>
#include <QTimeZone>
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

/// The ReplyTracker of one request of a TusUploadJob, fed from the request's reply hook.
class RequestTracker : public ReplyTracker
{
public:
    void track(QNetworkReply *reply) { replyCreated(reply); }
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

/** size bytes from start of the file behind a descriptor, read with pread(): one chunk of a TUS upload.
 *
 * Owns its descriptor, a duplicate of the upload's, and closes it in close(). Open it unbuffered,
 * so that pos() inside readData() is the offset in the chunk.
 */
class ChunkDevice : public QIODevice
{
public:
    ChunkDevice(int fd, qint64 start, qint64 size)
        : _fd(fd)
        , _start(start)
        , _size(size)
    {
    }
    ~ChunkDevice() override { closeDescriptor(); }

    bool isSequential() const override { return false; }
    qint64 size() const override { return _size; }
    void close() override
    {
        QIODevice::close();
        closeDescriptor();
    }

protected:
    qint64 readData(char *data, qint64 maxlen) override
    {
        const qint64 wanted = std::min(maxlen, _size - pos());
        if (wanted <= 0) {
            return 0;
        }
        while (true) {
            const ssize_t n = ::pread(_fd, data, static_cast<size_t>(wanted), _start + pos());
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                // shorter than when the chunk was cut: the file shrank
                setErrorString(n < 0 ? QString::fromLocal8Bit(strerror(errno)) : QStringLiteral("unexpected end of file"));
                return -1;
            }
            return n;
        }
    }
    qint64 writeData(const char *, qint64) override { return -1; }

private:
    void closeDescriptor()
    {
        if (_fd >= 0) {
            ::close(std::exchange(_fd, -1));
        }
    }

    int _fd;
    qint64 _start;
    qint64 _size;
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

qint64 nowSecs()
{
    return QDateTime::currentSecsSinceEpoch();
}

/// An HTTP date ("Wed, 25 Jun 2014 16:00:00 GMT", RFC 7231) in seconds since the epoch; 0 when it doesn't parse.
qint64 httpDateToSecs(const QByteArray &value)
{
    if (value.isEmpty()) {
        return 0;
    }
    const QString text = QString::fromLatin1(value).trimmed();
    QDateTime date = QDateTime::fromString(text, Qt::RFC2822Date);
    if (!date.isValid()) {
        date = QLocale::c().toDateTime(text, QStringLiteral("ddd, dd MMM yyyy HH:mm:ss 'GMT'"));
        date.setTimeZone(QTimeZone::UTC);
    }
    return date.isValid() ? date.toSecsSinceEpoch() : 0;
}

}

struct TransferManager::Result
{
    QString etag;
    // downloads
    qint64 size = 0;
    qint64 mtime = 0;
    /// downloads: the validated header; uploads: the one sent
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
    UploadResultCompletion uploadCompletion;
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

    // TUS uploads; source keeps the descriptor, each chunk reads a duplicate
    /// the target's parent item, for the upload row; empty: not resumable
    QString parentId;
    /// the target's name: relPath's last segment
    QString name;
    /// the upload row is read from and written to the store (decided when the checksum is known)
    bool resumable = false;
    /// the fingerprint and the state of the upload on the server; offset is the highest one confirmed
    std::optional<UploadRow> tusRow;
    /// not parented: deleted later, as complete() may run inside its signals
    QPointer<TusUploadJob> tus;
    /// the current TusUploadJob was started with the row's upload URL
    bool tusResumed = false;
    /// requests the current TusUploadJob started
    int tusJobRequests = 0;
    /// the offset the current TusUploadJob confirmed last; -1: none yet
    qint64 tusJobOffset = -1;
    /// timeouts in a row without progress in the current TusUploadJob
    int networkFailures = 0;
    /// the chunk the current request sends (that request's child)
    QPointer<QIODevice> chunk;
    /// the current request's reply; replyTracker points here
    std::unique_ptr<RequestTracker> tusTracker;
    /// the device factory found the source changed
    bool sourceChanged = false;
    /// a POST or PATCH of this upload was sent: not only HEADs (a resumed upload complete before the call sends none)
    bool tusSentBytes = false;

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
    upload(account, davUrl, relPath, QString(), fd, mtime, std::move(ifMatchEtag), ifNoneMatchAny, transferId,
        [completion = std::move(completion)](const Error &error, const UploadResult &result) {
            completion(error, result.etag, result.fileId, result.httpStatus);
        });
}

void TransferManager::upload(Account *account, const QUrl &davUrl, const QString &relPath, const QString &parentId, int fd, qint64 mtime,
    std::optional<QString> ifMatchEtag, bool ifNoneMatchAny, const QString &transferId, UploadResultCompletion completion)
{
    Q_ASSERT(completion);
    if (ifNoneMatchAny && ifMatchEtag && !ifMatchEtag->isEmpty()) {
        qCWarning(lcFpTransfers) << "Upload" << transferId << relPath << "asked for both If-Match and If-None-Match";
        if (fd >= 0) {
            ::close(fd);
        }
        completion({ErrorCode::CannotSynchronize, tr("The upload's conditions contradict each other"), {}}, {});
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
        completion({ErrorCode::CannotSynchronize, tr("Could not read the file to upload"), {}}, {});
        return;
    }
    if (_shuttingDown) {
        file->close();
        completion({ErrorCode::Cancelled, tr("The transfer was cancelled"), {}}, {});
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
    upload->parentId = parentId;
    upload->name = relPath.section(QLatin1Char('/'), -1);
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

void TransferManager::setResumeStore(ItemStore *store, const QString &spaceId)
{
    _store = store;
    _spaceId = spaceId;
    if (!_store) {
        return;
    }
    const int pruned = _store->pruneUploads(nowSecs());
    if (pruned > 0) {
        qCInfo(lcFpTransfers) << "Dropped" << pruned << "expired upload rows";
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
    upload->resumable = _store && !upload->parentId.isEmpty() && !targetInUse(upload);
    if (usesTus(upload)) {
        startTus(upload);
    } else {
        startPut(upload);
    }
}

bool TransferManager::usesTus(const Transfer *upload) const
{
    // only resumable uploads; If-Match stays on PUT: see upload()
    if (!upload->resumable || !upload->account || upload->ifMatchEtag || upload->checksumHeader.isEmpty() || upload->mtime <= 0) {
        return false;
    }
    const auto &tus = upload->account->capabilities().tusSupport();
    if (!tus.isValid() || !tus.extensions.contains(QStringLiteral("creation-with-upload"))) {
        return false;
    }
    const qint64 chunkSize = tus.max_chunk_size > 0 ? static_cast<qint64>(tus.max_chunk_size) : DefaultTusChunkSize;
    return upload->size > chunkSize;
}

bool TransferManager::targetInUse(const Transfer *upload) const
{
    return std::any_of(_running.cbegin(), _running.cend(), [upload](const auto &other) {
        return other.get() != upload && other->resumable && other->tusRow && other->parentId == upload->parentId && other->name == upload->name;
    });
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

void TransferManager::startTus(Transfer *upload)
{
    if (!upload->account) {
        complete(upload, {ErrorCode::ServerUnreachable, tr("The account was deleted before the transfer could start"), {}});
        return;
    }
    if (!sourceUnchanged(upload, upload->source->handle())) {
        return;
    }

    Q_ASSERT(upload->resumable && _store);
    UploadRow row;
    row.spaceId = _spaceId;
    row.parentId = upload->parentId;
    row.name = upload->name;
    row.size = upload->size;
    row.mtime = upload->mtime;
    row.checksum = upload->checksumHeader;

    bool resume = false;
    if (upload->resumable && _store) {
        if (auto stored = _store->upload(row.spaceId, row.parentId, row.name)) {
            const bool sameContent = stored->size == row.size && stored->mtime == row.mtime && stored->checksum == row.checksum;
            const bool expired = stored->expires <= nowSecs();
            if (sameContent && !expired && stored->uploadUrl.isValid()) {
                qCInfo(lcFpTransfers) << "Resuming the upload of" << upload->transferId << upload->relPath << "from" << stored->offset << "bytes";
                row = *stored;
                resume = true;
            } else {
                qCInfo(lcFpTransfers) << "Dropping the upload row of" << upload->relPath << (expired ? "(expired)" : "(other content)");
                if (!_store->removeUpload(row.spaceId, row.parentId, row.name)) {
                    qCWarning(lcFpTransfers) << "Could not remove the upload row of" << upload->relPath;
                }
            }
        }
    }
    upload->tusRow = row;
    startTusJob(upload, resume);
}

void TransferManager::startTusJob(Transfer *upload, bool resume)
{
    const QPointer<TransferManager> self(this);
    const quint64 serial = upload->serial;
    // called by the job right before each POST and PATCH; never completes the transfer itself (the job is on the stack)
    auto chunkFactory = [self, serial](qint64 offset, qint64 size, QString *error) -> std::unique_ptr<QIODevice> {
        Transfer *upload = self ? self->find(serial) : nullptr;
        if (!upload || !upload->source || !upload->source->isOpen()) {
            *error = TransferManager::tr("The transfer was cancelled");
            return nullptr;
        }
        const auto state = sourceStateOf(upload->source->handle());
        if (!state || !(*state == upload->sourceState)) {
            qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "changed since its checksum was taken";
            upload->sourceChanged = true;
            *error = TransferManager::tr("The file changed while it was being uploaded");
            return nullptr;
        }
        const int fd = ::dup(upload->source->handle());
        if (fd < 0) {
            *error = TransferManager::tr("Could not read the file to upload: %1").arg(QString::fromLocal8Bit(strerror(errno)));
            return nullptr;
        }
        auto chunk = std::make_unique<ChunkDevice>(fd, offset, size);
        if (!chunk->open(QIODevice::ReadOnly | QIODevice::Unbuffered)) {
            *error = TransferManager::tr("Could not read the file to upload: %1").arg(chunk->errorString());
            return nullptr;
        }
        upload->chunk = chunk.get();
        return chunk;
    };

    // not parented to us: a completion may destroy us while the job is inside its own signal
    auto tus = new TusUploadJob(upload->account, upload->davUrl, upload->relPath, chunkFactory, upload->size, upload->mtime, upload->checksumHeader);
    QMap<QByteArray, QByteArray> headers;
    // as PropagateUploadCommon::headers(); TusUploadJob also sends it as metadata
    headers[QByteArrayLiteral("X-OC-Mtime")] = QByteArray::number(upload->mtime);
    if (upload->ifNoneMatchAny) {
        // only if nothing has the name: checked when the upload is created
        headers[QByteArrayLiteral("If-None-Match")] = QByteArrayLiteral("*");
    }
    tus->setHeaders(headers);
    if (resume) {
        tus->setResumeUrl(upload->tusRow->uploadUrl);
    }
    upload->tus = tus;
    upload->tusResumed = resume;
    upload->tusJobRequests = 0;
    upload->tusJobOffset = -1;
    upload->networkFailures = 0;

    // upload stays valid while connected: complete() disconnects before destroying it
    connect(tus, &TusUploadJob::requestStarted, this, [this, upload, tus](AbstractNetworkJob *request) {
        const JobCallbackScope scope(this, tus);
        onTusRequestStarted(upload, request);
    });
    connect(tus, &TusUploadJob::offsetConfirmed, this, [this, upload, tus](qint64 offset) {
        const JobCallbackScope scope(this, tus);
        onTusOffsetConfirmed(upload, offset);
    });
    connect(tus, &TusUploadJob::progress, this, [this, upload, tus](qint64 done, qint64 total) {
        const JobCallbackScope scope(this, tus);
        if (upload->watchdog) {
            upload->watchdog->start();
        }
        Q_EMIT progress(upload->transferId, done, total);
    });
    connect(tus, &TusUploadJob::finished, this, [this, upload, tus] {
        const JobCallbackScope scope(this, tus);
        onTusFinished(upload);
    });
    if (!upload->watchdog) {
        watchTransfer(upload, uploadTimeout(_timeout, upload->size));
    }

    qCInfo(lcFpTransfers) << (resume ? "Resuming" : "Uploading") << upload->transferId << upload->relPath << upload->size << "bytes with TUS"
                          << upload->checksumHeader;
    // may complete the transfer and destroy us
    tus->start();
}

void TransferManager::onTusRequestStarted(Transfer *upload, AbstractNetworkJob *request)
{
    const auto timeout = uploadTimeout(_timeout, upload->size);
    request->setTimeout(timeout);
    upload->job = request;
    ++upload->tusJobRequests;
    upload->tusTracker = std::make_unique<RequestTracker>();
    upload->replyTracker = upload->tusTracker.get();
    if (upload->watchdog) {
        upload->watchdog->start();
    }

    auto simpleJob = qobject_cast<SimpleNetworkJob *>(request);
    Q_ASSERT(simpleJob);
    if (!simpleJob) {
        return;
    }
    const QPointer<TransferManager> self(this);
    const quint64 serial = upload->serial;
    const QPointer<TusUploadJob> tus = upload->tus;
    // a hook can't be removed: it finds the transfer anew, and ignores a request that isn't its current one
    simpleJob->addNewReplyHook([self, serial, request, tus](QNetworkReply *reply) {
        Transfer *upload = self ? self->find(serial) : nullptr;
        if (!upload || upload->job != request || !upload->tusTracker) {
            return;
        }
        const JobCallbackScope scope(self, tus);
        upload->tusTracker->track(reply);
        if (HttpLogger::requestVerb(*reply) != "HEAD") {
            upload->tusSentBytes = true;
        }
        // a request parked for a credential refresh is resent later: by then the file may have changed
        self->sourceUnchanged(upload, upload->source->handle());
    });
}

void TransferManager::onTusOffsetConfirmed(Transfer *upload, qint64 offset)
{
    TusUploadJob *tus = upload->tus;
    Q_ASSERT(tus);
    SimpleNetworkJob *request = tus->lastRequest();
    QNetworkReply *reply = request ? request->reply() : nullptr;
    const int httpStatus = reply ? reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
    if (httpStatus / 100 != 2) {
        // NoError is not success: the AccessManager doesn't follow redirects
        const Error error = errorForFailedRequest(QNetworkReply::NoError, httpStatus, false,
            tr("Unexpected reply %1 from the server (Location: %2)")
                .arg(QString::number(httpStatus), reply ? QString::fromUtf8(reply->rawHeader("Location")) : QString()));
        qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "failed:" << error.message;
        Result result;
        result.httpStatus = httpStatus;
        complete(upload, error, result);
        return;
    }
    if (!tus->uploadUrl().isValid()) {
        qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "got no upload URL";
        Result result;
        result.httpStatus = httpStatus;
        complete(upload, {ErrorCode::CannotSynchronize, tr("The server did not say where to send the rest of the upload"), {}}, result);
        return;
    }
    if (upload->watchdog) {
        upload->watchdog->start();
    }

    UploadRow &row = *upload->tusRow;
    const QByteArray verb = HttpLogger::requestVerb(*reply);
    // what this job had confirmed before this request
    const qint64 before = std::exchange(upload->tusJobOffset, offset);
    if (verb == "POST") {
        row.uploadUrl = tus->uploadUrl();
        row.created = nowSecs();
        row.expires = row.created + std::chrono::duration_cast<std::chrono::seconds>(UploadRowLifetime).count();
        row.offset = offset;
        row.resumes = 0;
    }
    // the server's own expiry, when earlier than ours
    const qint64 serverExpires = httpDateToSecs(reply->rawHeader("Upload-Expires"));
    const bool expiresEarlier = serverExpires > 0 && serverExpires < row.expires;
    if (expiresEarlier) {
        row.expires = serverExpires;
    }
    if (verb == "POST") {
        saveUploadRow(upload);
        return;
    }

    bool stalled = false;
    if (verb == "HEAD") {
        if (upload->tusJobRequests > 1) {
            // TusUploadJob asks after a timed-out request: a network failure, unless it took bytes
            if (offset > before) {
                upload->networkFailures = 0;
            } else if (++upload->networkFailures > MaxNetworkFailuresPerJob) {
                qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "timed out" << upload->networkFailures
                                         << "times in a row without progress";
                saveUploadRow(upload);
                Result result;
                result.httpStatus = httpStatus;
                complete(upload, {ErrorCode::ServerUnreachable, tr("The connection keeps timing out"), {}}, result);
                return;
            }
        }
        // the server lost bytes it had confirmed
        stalled = offset < row.offset;
    } else {
        // a PATCH the server took no byte of
        stalled = offset <= before;
        if (!stalled) {
            upload->networkFailures = 0;
        }
    }
    if (offset > row.offset) {
        row.offset = offset;
        row.resumes = 0;
        saveUploadRow(upload);
        return;
    }
    if (!stalled) {
        if (expiresEarlier) {
            saveUploadRow(upload);
        }
        return;
    }

    ++row.resumes;
    qCInfo(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << verb << "confirmed" << offset << "bytes, no progress beyond" << row.offset
                          << "; count" << row.resumes;
    if (row.resumes <= MaxResumesWithoutProgress) {
        saveUploadRow(upload);
        return;
    }
    removeUploadRow(upload);
    if (!row.restarted) {
        qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "starts over after" << MaxResumesWithoutProgress
                                 << "confirmations without progress";
        row.restarted = true;
        startTusOver(upload);
        return;
    }
    qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "gives up: no progress after starting over";
    Result result;
    result.httpStatus = httpStatus;
    complete(upload, {ErrorCode::CannotSynchronize, tr("The server does not accept the rest of the upload"), {}}, result);
}

void TransferManager::onTusFinished(Transfer *upload)
{
    TusUploadJob *tus = upload->tus;
    Q_ASSERT(tus);
    Result result;
    result.httpStatus = tus->httpStatusCode();

    if (tus->error() == QNetworkReply::NoError && !upload->tusSentBytes) {
        // the server had the upload whole before this call (the reply to its last chunk was lost): when it completed, the file
        // was ours, but anything may have been written to the name since, and nothing here tells. Not a success: the caller looks
        // at what the server has (as after any failure), and the row, which led here, goes
        qCWarning(lcFpTransfers) << "The resumed upload of" << upload->transferId << upload->relPath
                                 << "was complete before this call: whether the server still holds it is unknown";
        removeUploadRow(upload);
        const QString name = upload->relPath.section(QLatin1Char('/'), -1);
        complete(upload, {ErrorCode::CannotSynchronize, tr("The upload of %1 had completed earlier; please try again").arg(name), {}}, result);
        return;
    }
    if (tus->error() == QNetworkReply::NoError) {
        qCInfo(lcFpTransfers) << "Uploaded" << upload->transferId << upload->relPath << upload->size << "bytes with TUS";
        removeUploadRow(upload);
        result.etag = Utility::normalizeEtag(tus->etag());
        result.fileId = QString::fromUtf8(tus->fileId());
        result.checksum = upload->checksumHeader;
        complete(upload, {}, result);
        return;
    }

    SimpleNetworkJob *request = tus->lastRequest();
    if (!request) {
        // nothing to classify: no chunk could be had, the request was dropped, or the offset was bad
        Error error;
        switch (tus->error()) {
        case QNetworkReply::ProtocolFailure:
            // the upload URL is not worth resuming
            removeUploadRow(upload);
            error = {ErrorCode::CannotSynchronize, tus->errorString(), {}};
            break;
        case QNetworkReply::OperationCanceledError:
            if (credentialsPending(upload->account)) {
                error = {ErrorCode::NotAuthenticated, tr("The transfer is waiting for credentials"), {}};
            } else {
                error = {ErrorCode::ServerUnreachable, tr("The transfer was interrupted"), {}};
            }
            break;
        default:
            if (upload->sourceChanged) {
                // retryable: the system issues the write again with the new content
                removeUploadRow(upload);
                error = {ErrorCode::CannotSynchronize, tr("The file changed while it was being uploaded"), {}};
            } else {
                error = {ErrorCode::CannotSynchronize, tus->errorString(), {}};
            }
            break;
        }
        qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "failed:" << error.message;
        complete(upload, error, result);
        return;
    }

    QNetworkReply *reply = request->reply();
    const int httpStatus = result.httpStatus;
    const QString message = httpStatus >= 400 ? request->errorStringParsingBody() : request->errorString();
    Error error;
    if (HttpLogger::requestVerb(*reply) == "POST") {
        // the creation answers as a PUT would
        error = httpStatus == 409 ? Error{ErrorCode::NoSuchItem, message, {}} : errorForFailedRequest(reply->error(), httpStatus, request->timedOut(), message);
    } else if (upload->tusResumed && httpStatus >= 400 && httpStatus < 500 && httpStatus != 401 && httpStatus != 409 && httpStatus != 423 && httpStatus != 429) {
        // gone, its token expired, or refused otherwise: resuming it again would fail the same way
        qCWarning(lcFpTransfers) << "The server refuses the resumed upload of" << upload->transferId << upload->relPath << "at" << tus->uploadUrl()
                                 << "with" << httpStatus << "- starting over";
        removeUploadRow(upload);
        startTusOver(upload);
        return;
    } else if (httpStatus == 404 || httpStatus == 410) {
        qCWarning(lcFpTransfers) << "The server no longer has the upload of" << upload->transferId << upload->relPath << "at" << tus->uploadUrl();
        removeUploadRow(upload);
        error = {ErrorCode::CannotSynchronize, message, {}};
    } else if (httpStatus == 409) {
        // the offset we sent isn't the server's: the next resume asks it
        error = {ErrorCode::CannotSynchronize, message, {}};
    } else {
        error = errorForFailedRequest(reply->error(), httpStatus, request->timedOut(), message);
    }
    qCWarning(lcFpTransfers) << "Upload" << upload->transferId << upload->relPath << "failed:" << httpStatus << error.message;
    complete(upload, error, result);
}

void TransferManager::startTusOver(Transfer *upload)
{
    discardTus(upload);
    UploadRow &row = *upload->tusRow;
    row.uploadUrl.clear();
    row.offset = 0;
    row.resumes = 0;
    row.created = 0;
    startTusJob(upload, false);
}

void TransferManager::discardTus(Transfer *upload)
{
    QPointer<TusUploadJob> tus = upload->tus;
    upload->tus.clear();
    upload->job.clear();
    upload->replyTracker = nullptr;
    upload->tusTracker.reset();
    if (tus) {
        tus->disconnect(this);
        // cancels the request in flight, which still owns its chunk
        tus->abort();
    }
    if (upload->chunk) {
        upload->chunk->close();
        upload->chunk.clear();
    }
    if (!tus) {
        return;
    }
    const bool emitting = std::find(_emittingJobs.cbegin(), _emittingJobs.cend(), tus.data()) != _emittingJobs.cend()
        || std::find(_emittingJobs.cbegin(), _emittingJobs.cend(), nullptr) != _emittingJobs.cend();
    if (emitting) {
        // inside its own signal, or one of its requests' (or one of unknown origin)
        tus->deleteLater();
    } else {
        // at once, so that a parked request is gone from the JobQueue before it can be retried
        delete tus.data();
    }
}

void TransferManager::saveUploadRow(Transfer *upload)
{
    if (!_store || !upload->resumable || !upload->tusRow || upload->tusRow->uploadUrl.isEmpty()) {
        return;
    }
    if (!_store->saveUpload(*upload->tusRow)) {
        qCWarning(lcFpTransfers) << "Could not save the upload row of" << upload->relPath;
    }
}

void TransferManager::removeUploadRow(Transfer *upload)
{
    if (!_store || !upload->resumable || !upload->tusRow) {
        return;
    }
    if (!_store->removeUpload(upload->tusRow->spaceId, upload->tusRow->parentId, upload->tusRow->name)) {
        qCWarning(lcFpTransfers) << "Could not remove the upload row of" << upload->relPath;
    }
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
    watchTransfer(transfer, timeout);
}

void TransferManager::watchTransfer(Transfer *transfer, std::chrono::seconds timeout)
{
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
    result.checksum = upload->checksumHeader;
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

    if (owned->tus) {
        // also clears job: the TusUploadJob owns its requests
        discardTus(owned.get());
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
        uploadCompletion(error, UploadResult{result.etag, result.fileId, result.httpStatus, result.checksum});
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
