// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "transfermanager.h"

#include "itemstore.h"
#include "remotelisting.h"

#include "common/checksums.h"
#include "creds/abstractcredentials.h"
#include "httplogger.h"
#include "jobqueue.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QBuffer>
#include <QtTest>

#include <array>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

using namespace OCC;
using namespace OCC::FileProvider;
using namespace std::chrono_literals;

namespace {

FakeAM *fakeAm(Account *account)
{
    return static_cast<FakeAM *>(account->accessManager());
}

bool isClosed(int fd)
{
    return fcntl(fd, F_GETFD) == -1 && errno == EBADF;
}

struct Outcome
{
    int calls = 0;
    Error error;
    QString etag;
    qint64 size = -1;
    qint64 mtime = -1;
    QByteArray checksum;
    bool fdClosedAtCompletion = false;
};

TransferManager::DownloadCompletion recorder(Outcome &outcome, int fd)
{
    return [&outcome, fd](const Error &error, const QString &etag, qint64 size, qint64 mtime, const QByteArray &checksum) {
        ++outcome.calls;
        outcome.error = error;
        outcome.etag = etag;
        outcome.size = size;
        outcome.mtime = mtime;
        outcome.checksum = checksum;
        outcome.fdClosedAtCompletion = fd < 0 || isClosed(fd);
    };
}

/// A reply with a fixed status, headers and body.
class ScriptedReply : public FakeReply
{
public:
    ScriptedReply(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent, int status, const QByteArray &body,
        const QList<std::pair<QByteArray, QByteArray>> &headers)
        : FakeReply(parent)
        , _body(body)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(op);
        open(QIODevice::ReadOnly);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        for (const auto &[name, value] : headers) {
            setRawHeader(name, value);
        }
        QMetaObject::invokeMethod(
            this,
            [this] {
                if (_uploaded >= 0) {
                    Q_EMIT uploadProgress(_uploaded, _uploaded);
                }
                Q_EMIT metaDataChanged();
                Q_EMIT downloadProgress(_body.size(), _body.size());
                if (bytesAvailable()) {
                    Q_EMIT readyRead();
                }
                checkedFinished();
            },
            Qt::QueuedConnection);
    }

    qint64 readData(char *buf, qint64 max) override
    {
        max = std::min<qint64>(max, _body.size());
        memcpy(buf, _body.constData(), max);
        _body.remove(0, max);
        return max;
    }
    qint64 bytesAvailable() const override { return _body.size() + QIODevice::bytesAvailable(); }

    /// Reports this many bytes of the request body sent, before the reply.
    void setUploaded(qint64 bytes) { _uploaded = bytes; }

private:
    QByteArray _body;
    qint64 _uploaded = -1;
};

/// A 200 whose body arrives after a number of progress ticks; ignores the FakeAM's own
/// (total-time) transfer timeout, which real Qt restarts on progress.
class StreamingReply : public FakeReply
{
public:
    StreamingReply(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent, const QByteArray &body, int ticks,
        std::chrono::milliseconds interval)
        : FakeReply(parent)
        , _body(body)
        , _ticks(ticks)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(op);
        open(QIODevice::ReadOnly);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
        setRawHeader("ETag", "\"streamed\"");
        setRawHeader("Content-Length", QByteArray::number(body.size()));
        QMetaObject::invokeMethod(this, [this] { Q_EMIT metaDataChanged(); }, Qt::QueuedConnection);
        auto timer = new QTimer(this);
        timer->setInterval(interval);
        QObject::connect(timer, &QTimer::timeout, this, [this, timer] {
            if (_tick < _ticks) {
                ++_tick;
                Q_EMIT downloadProgress(_tick, _ticks + 1);
                return;
            }
            timer->stop();
            Q_EMIT downloadProgress(_ticks + 1, _ticks + 1);
            Q_EMIT readyRead();
            checkedFinished();
        });
        timer->start();
    }

    void abort() override { }
    qint64 readData(char *buf, qint64 max) override
    {
        max = std::min<qint64>(max, _body.size());
        memcpy(buf, _body.constData(), max);
        _body.remove(0, max);
        return max;
    }
    qint64 bytesAvailable() const override { return _body.size() + QIODevice::bytesAvailable(); }

private:
    QByteArray _body;
    int _ticks;
    int _tick = 0;
};

/// A 200 whose body arrives in fixed-size chunks, one readyRead per event-loop turn (like a real socket).
class ChunkedReply : public FakeReply
{
public:
    ChunkedReply(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent, const QByteArray &body, qint64 chunk,
        const QList<std::pair<QByteArray, QByteArray>> &headers)
        : FakeReply(parent)
        , _body(body)
        , _chunk(chunk)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(op);
        open(QIODevice::ReadOnly);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
        setRawHeader("ETag", "\"chunked\"");
        setRawHeader("Content-Length", QByteArray::number(body.size()));
        for (const auto &[name, value] : headers) {
            setRawHeader(name, value);
        }
        QMetaObject::invokeMethod(this, [this] { Q_EMIT metaDataChanged(); next(); }, Qt::QueuedConnection);
    }

    qint64 readData(char *buf, qint64 max) override
    {
        max = std::min<qint64>(max, _available);
        memcpy(buf, _body.constData() + _read, max);
        _read += max;
        _available -= max;
        return max;
    }
    qint64 bytesAvailable() const override { return _available + QIODevice::bytesAvailable(); }

private:
    void next()
    {
        if (_delivered < _body.size()) {
            const qint64 n = std::min<qint64>(_chunk, _body.size() - _delivered);
            _delivered += n;
            _available += n;
            Q_EMIT downloadProgress(_delivered, _body.size());
            Q_EMIT readyRead();
            QMetaObject::invokeMethod(this, [this] { next(); }, Qt::QueuedConnection);
        } else {
            checkedFinished();
        }
    }

    QByteArray _body;
    qint64 _chunk;
    qint64 _delivered = 0;
    qint64 _read = 0;
    qint64 _available = 0;
};

/// A reply that stays open until release() is called, then delivers a small 200.
class GatedReply : public FakeReply
{
public:
    GatedReply(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent)
        : FakeReply(parent)
    {
        setRequest(request);
        setUrl(request.url());
        setOperation(op);
        open(QIODevice::ReadOnly);
    }

    void release()
    {
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
        setRawHeader("ETag", "\"gated\"");
        _body = "ok";
        Q_EMIT metaDataChanged();
        Q_EMIT downloadProgress(2, 2);
        Q_EMIT readyRead();
        checkedFinished();
    }

    void abort() override
    {
        setError(QNetworkReply::OperationCanceledError, QStringLiteral("aborted"));
        checkedFinished();
    }
    qint64 readData(char *buf, qint64 max) override
    {
        max = std::min<qint64>(max, _body.size());
        memcpy(buf, _body.constData(), max);
        _body.remove(0, max);
        return max;
    }
    qint64 bytesAvailable() const override { return _body.size() + QIODevice::bytesAvailable(); }

private:
    QByteArray _body;
};

/// A reply that never answers and outlives Qt's transfer timeout (its first abort), like a
/// connection stalled where the timeout doesn't reach; a later abort ends it.
class StuckReply : public GatedReply
{
public:
    using GatedReply::GatedReply;

    void abort() override
    {
        if (_abortsIgnored++ > 0) {
            GatedReply::abort();
        }
    }

private:
    int _abortsIgnored = 0;
};

QByteArray checksumOf(const QByteArray &data, CheckSums::Algorithm algorithm)
{
    QBuffer buffer;
    buffer.setData(data);
    buffer.open(QIODevice::ReadOnly);
    return ComputeChecksum::computeNow(&buffer, algorithm);
}

struct UploadOutcome
{
    int calls = 0;
    Error error;
    QString etag;
    QString fileId;
    int httpStatus = -1;
    bool fdClosedAtCompletion = false;
    /// only from the resumable upload()
    QByteArray checksum;
};

TransferManager::UploadResultCompletion resultRecorder(UploadOutcome &outcome, int fd)
{
    return [&outcome, fd](const Error &error, const TransferManager::UploadResult &result) {
        ++outcome.calls;
        outcome.error = error;
        outcome.etag = result.etag;
        outcome.fileId = result.fileId;
        outcome.httpStatus = result.httpStatus;
        outcome.checksum = result.checksum;
        outcome.fdClosedAtCompletion = fd < 0 || isClosed(fd);
    };
}

TransferManager::UploadCompletion uploadRecorder(UploadOutcome &outcome, int fd)
{
    return [&outcome, fd](const Error &error, const QString &etag, const QString &fileId, int httpStatus) {
        ++outcome.calls;
        outcome.error = error;
        outcome.etag = etag;
        outcome.fileId = fileId;
        outcome.httpStatus = httpStatus;
        outcome.fdClosedAtCompletion = fd < 0 || isClosed(fd);
    };
}

bool isPut(QNetworkAccessManager::Operation op, const QNetworkRequest &request)
{
    return op == QNetworkAccessManager::PutOperation || request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray() == "PUT";
}

/// A PUT as the fake server saw it.
struct SeenPut
{
    QNetworkRequest request;
    QByteArray body;
};

/// Records a PUT without consuming its body (the FakeAM may still read it).
SeenPut seePut(const QNetworkRequest &request, QIODevice *body)
{
    return {request, body ? body->peek(body->bytesAvailable()) : QByteArray()};
}

QByteArray pseudoRandom(qsizetype size)
{
    QByteArray data(size, Qt::Uninitialized);
    quint32 state = 4711;
    for (auto &c : data) {
        state = state * 1664525u + 1013904223u;
        c = static_cast<char>(state >> 24);
    }
    return data;
}

/// The account's capabilities with TUS (creation-with-upload unless other extensions are given) and this checksum type.
void setTusCapabilities(Account *account, quint64 maxChunkSize, CheckSums::Algorithm checksum = CheckSums::Algorithm::SHA1,
    const QString &extensions = QStringLiteral("creation,creation-with-upload"))
{
    auto capabilities = TestUtils::testCapabilities(checksum);
    if (checksum == CheckSums::Algorithm::PARSE_ERROR) {
        // a type the client doesn't know: no checksum is sent
        capabilities.insert(QStringLiteral("checksums"),
            QVariantMap{{QStringLiteral("preferredUploadType"), QStringLiteral("FOO")}, {QStringLiteral("supportedTypes"), QVariantList{}}});
    }
    capabilities[QStringLiteral("files")] = QVariantMap{{QStringLiteral("tus_support"),
        QVariantMap{{QStringLiteral("version"), QStringLiteral("1.0.0")}, {QStringLiteral("resumable"), QStringLiteral("1.0.0")},
            {QStringLiteral("extension"), extensions}, {QStringLiteral("max_chunk_size"), maxChunkSize}}}};
    account->setCapabilities({account->url(), capabilities});
}

QNetworkReply *failWith(QNetworkReply::NetworkError error, QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent)
{
    auto *reply = new FakeErrorReply(op, request, parent, 0);
    reply->setError(error, QStringLiteral("injected"));
    return reply;
}

/** A TUS server on the FakeAM, as oCIS answers: creation-with-upload POST, then HEAD and PATCH to
 * <account>/tus/<n>. A finished upload becomes a file in the remote tree; its reply has no etag.
 * If-None-Match: * on the POST is honoured (412 when the name is taken). PUT and every other request
 * go to the FakeAM.
 */
class FakeTus
{
public:
    struct Upload
    {
        QString path;
        qint64 length = 0;
        qint64 mtime = 0;
        QByteArray data;
        bool done = false;
    };
    struct Seen
    {
        QByteArray verb;
        QNetworkRequest request;
        qint64 bodySize = 0;
    };

    explicit FakeTus(Account *account)
        : _account(account)
    {
        fakeAm(account)->setOverride(
            [this](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) { return handle(op, request, body); });
    }

    int count(const QByteArray &verb) const
    {
        return static_cast<int>(std::count_if(seen.cbegin(), seen.cend(), [&](const Seen &s) { return s.verb == verb; }));
    }
    /// "POST", "HEAD", "PATCH@<offset>", "PUT" for each request seen, then forgets them.
    QStringList takeVerbs()
    {
        QStringList out;
        for (const auto &s : std::as_const(seen)) {
            out.append(s.verb == "PATCH" ? QStringLiteral("PATCH@") + QString::fromUtf8(s.request.rawHeader("Upload-Offset")) : QString::fromUtf8(s.verb));
        }
        seen.clear();
        return out;
    }
    QByteArray dataOf(const QString &path) const
    {
        for (const auto &upload : uploads) {
            if (upload.path == path && upload.done) {
                return upload.data;
            }
        }
        return {};
    }

    QList<Seen> seen;
    QMap<QString, Upload> uploads;
    /// accept at most this many bytes of each POST or PATCH body; -1: all
    qint64 acceptLimit = -1;
    /// sent as Upload-Expires with the replies to POST and PATCH when not empty
    QByteArray uploadExpires;

    /// The server loses the bytes of every upload beyond size.
    void truncateAll(qint64 size)
    {
        for (auto &upload : uploads) {
            upload.data.truncate(size);
        }
    }
    /// consulted for every request after it is recorded; return a reply to replace the server's
    std::function<QNetworkReply *(const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &)> hook;

private:
    QNetworkReply *handle(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body)
    {
        auto *am = fakeAm(_account);
        const QByteArray verb = HttpLogger::requestVerb(op, request);
        // a PUT's body is the FakeAM's to read
        const QByteArray payload = (verb == "POST" || verb == "PATCH") && body ? body->readAll() : QByteArray();
        seen.append({verb, request, payload.size()});
        if (hook) {
            if (auto *reply = hook(verb, op, request)) {
                return reply;
            }
        }
        if (verb == "POST") {
            return create(op, request, payload);
        }
        if (verb != "HEAD" && verb != "PATCH") {
            return nullptr;
        }
        const QString location = request.url().toString();
        if (!uploads.contains(location)) {
            return new FakeErrorReply(op, request, am, 404);
        }
        const Upload &upload = uploads[location];
        if (verb == "HEAD") {
            return new ScriptedReply(op, request, am, 200, {},
                {{"Upload-Offset", QByteArray::number(upload.data.size())}, {"Upload-Length", QByteArray::number(upload.length)}, {"Tus-Resumable", "1.0.0"}});
        }
        if (request.rawHeader("Upload-Offset").toLongLong() != upload.data.size()) {
            return new FakeErrorReply(op, request, am, 409);
        }
        return accept(op, request, location, payload, 204);
    }

    QNetworkReply *create(QNetworkAccessManager::Operation op, const QNetworkRequest &request, const QByteArray &payload)
    {
        auto *am = fakeAm(_account);
        QMap<QByteArray, QByteArray> metadata;
        for (const auto &pair : request.rawHeader("Upload-Metadata").split(',')) {
            const auto parts = pair.split(' ');
            metadata[parts.value(0)] = QByteArray::fromBase64(parts.value(1));
        }
        const QString path = QString::fromUtf8(metadata.value("filename"));
        if (request.rawHeader("If-None-Match") == "*" && am->currentRemoteState().find(path)) {
            return new FakeErrorReply(op, request, am, 412);
        }
        const QString location = _account->url().toString() + QStringLiteral("/tus/") + QString::number(++_next);
        Upload &upload = uploads[location];
        upload.path = path;
        upload.length = request.rawHeader("Upload-Length").toLongLong();
        upload.mtime = metadata.value("mtime").toLongLong();
        return accept(op, request, location, payload, 201);
    }

    QNetworkReply *accept(QNetworkAccessManager::Operation op, const QNetworkRequest &request, const QString &location, const QByteArray &payload, int status)
    {
        auto *am = fakeAm(_account);
        Upload &upload = uploads[location];
        upload.data.append(acceptLimit < 0 ? payload : payload.left(acceptLimit));
        QList<std::pair<QByteArray, QByteArray>> headers{{"Upload-Offset", QByteArray::number(upload.data.size())}, {"Tus-Resumable", "1.0.0"}};
        if (status == 201) {
            headers.append({"Location", location.toUtf8()});
        }
        if (!uploadExpires.isEmpty()) {
            headers.append({"Upload-Expires", uploadExpires});
        }
        if (upload.data.size() == upload.length && !upload.done) {
            upload.done = true;
            FileInfo &root = am->currentRemoteState();
            FileInfo *info = root.find(upload.path);
            if (info) {
                info->contentSize = upload.length;
                info->contentChar = upload.data.at(0);
            } else {
                info = root.create(upload.path, upload.length, upload.data.at(0));
            }
            info->fileSize = info->contentSize;
            info->setLastModifiedFromSecondsUTC(upload.mtime);
            root.find(upload.path, /*invalidate_etags=*/true);
            // as oCIS: an OC-FileID, no etag
            headers.append({"OC-FileID", info->fileId});
        }
        auto *reply = new ScriptedReply(op, request, am, status, {}, headers);
        reply->setUploaded(payload.size());
        return reply;
    }

    Account *_account;
    int _next = 0;
};

}

class TestTransferManager : public QObject
{
    Q_OBJECT

    QTemporaryDir _dir = TestUtils::createTempDir();
    int _fileCounter = 0;

    /// A fresh file opened write-only, like the extension's handle. Returns (fd, path).
    std::pair<int, QString> newDestination()
    {
        const QString path = _dir.filePath(QStringLiteral("dest%1").arg(++_fileCounter));
        const int fd = ::open(QFile::encodeName(path).constData(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        return {fd, path};
    }

    static QByteArray contents(const QString &path)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            return QByteArrayLiteral("<unreadable>");
        }
        return file.readAll();
    }

    /// A file with content, opened read-only like the extension's handle. Returns (fd, path).
    std::pair<int, QString> newSource(const QByteArray &content)
    {
        const QString path = _dir.filePath(QStringLiteral("src%1").arg(++_fileCounter));
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(content) != content.size()) {
            return {-1, path};
        }
        file.close();
        return {::open(QFile::encodeName(path).constData(), O_RDONLY), path};
    }

    /// A sparse file of size bytes, opened read-only.
    std::pair<int, QString> newSparseSource(qint64 size)
    {
        const QString path = _dir.filePath(QStringLiteral("sparse%1").arg(++_fileCounter));
        const int writeFd = ::open(QFile::encodeName(path).constData(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (writeFd < 0 || ::ftruncate(writeFd, size) != 0) {
            return {-1, path};
        }
        ::close(writeFd);
        return {::open(QFile::encodeName(path).constData(), O_RDONLY), path};
    }

    /// The number of descriptors open in this process.
    static int openDescriptors()
    {
        int count = 0;
        for (int fd = 0; fd < 4096; ++fd) {
            if (fcntl(fd, F_GETFD) != -1) {
                ++count;
            }
        }
        return count;
    }

    /// The account's preferred upload checksum type; false when the capabilities don't yield it.
    static bool setChecksumType(Account *account, CheckSums::Algorithm type)
    {
        account->setCapabilities({account->url(), TestUtils::testCapabilities(type)});
        return account->capabilities().uploadChecksumType() == type;
    }

    /// The item store file of the current test function and data row.
    QString storePath() const
    {
        QString name = QStringLiteral("store-%1-%2").arg(QString::fromUtf8(QTest::currentTestFunction()), QString::fromUtf8(QTest::currentDataTag()));
        name.replace(QLatin1Char('/'), QLatin1Char('_'));
        return _dir.filePath(name + QStringLiteral("/items.db"));
    }

    /// The item store at storePath(), for upload rows.
    std::unique_ptr<ItemStore> openStore()
    {
        auto store = std::make_unique<ItemStore>();
        const auto opened = store->open(storePath());
        return opened ? std::move(store) : nullptr;
    }

    /// The rows of openStore()'s uploads table, read on a connection of its own.
    int uploadRowCount()
    {
        SqlDatabase db;
        if (!db.openOrCreateReadWrite(storePath())) {
            return -1;
        }
        SqlQuery query(db);
        if (query.prepare("SELECT COUNT(*) FROM uploads", /*allow_failure=*/true) != 0 || !query.next().hasData) {
            return -1;
        }
        return query.intValue(0);
    }

    /// upload() of the file at path as the system issues it, with a fresh descriptor each time; waits for the completion.
    UploadOutcome uploadFile(TransferManager &manager, Account *account, const QString &relPath, const QString &path, qint64 mtime = 1700000000,
        std::optional<QString> ifMatch = std::nullopt, bool ifNoneMatchAny = false, const QString &parentId = QStringLiteral("parent"))
    {
        UploadOutcome outcome;
        const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY);
        manager.upload(account, account->davUrl(), relPath, parentId, fd, mtime, ifMatch, ifNoneMatchAny, QStringLiteral("t"), resultRecorder(outcome, fd));
        if (!QTest::qWaitFor([&] { return outcome.calls > 0; }, 20s)) {
            outcome.calls = -1;
        }
        return outcome;
    }

private Q_SLOTS:
    void testDownloadWritesIntoTheDescriptor()
    {
        FileInfo root;
        root.mkdir(QStringLiteral("dir"));
        root.insert(QStringLiteral("dir/f.txt"), 100_B, 'x');
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();

        Outcome outcome;
        TransferManager manager;
        QList<std::tuple<QString, qint64, qint64>> progress;
        connect(&manager, &TransferManager::progress, this, [&](const QString &id, qint64 done, qint64 total) { progress.append({id, done, total}); });

        const auto [fd, path] = newDestination();
        QVERIFY(fd >= 0);
        manager.download(account, account->davUrl(), QStringLiteral("dir/f.txt"), fd, {}, QStringLiteral("t1"), recorder(outcome, fd));
        QCOMPARE(outcome.calls, 0);
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(contents(path), QByteArray(100, 'x'));
        QCOMPARE(outcome.size, 100);
        QCOMPARE(outcome.etag, QString::fromUtf8(fakeAm(account)->currentRemoteState().find(QStringLiteral("dir/f.txt"))->etag));
        // FakeGetReply sends no checksum and no Last-Modified
        QCOMPARE(outcome.checksum, QByteArray());
        QCOMPARE(outcome.mtime, 0);
        QCOMPARE(manager.runningCount(), 0);
        QTest::qWait(20);
        QCOMPARE(outcome.calls, 1);
    }

    void testHeadersAndProgress()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        const QByteArray body = "hello world";
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new ScriptedReply(op, request, fakeAm(account), 200, body,
                {{"ETag", "\"server-etag\""}, {"Content-Length", QByteArray::number(body.size())}, {"Last-Modified", "Tue, 14 Nov 2023 22:13:20 GMT"}});
        });

        Outcome outcome;
        TransferManager manager;
        QList<std::tuple<QString, qint64, qint64>> progress;
        connect(&manager, &TransferManager::progress, this, [&](const QString &id, qint64 done, qint64 total) { progress.append({id, done, total}); });
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("f"), fd, {}, QStringLiteral("t1"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(outcome.etag, QStringLiteral("server-etag"));
        QCOMPARE(outcome.mtime, 1700000000);
        QCOMPARE(contents(path), body);
        QVERIFY(!progress.isEmpty());
        QCOMPARE(progress.last(), std::make_tuple(QStringLiteral("t1"), qint64(body.size()), qint64(body.size())));
    }

    void testChecksumValidated_data()
    {
        QTest::addColumn<QByteArray>("headerName");
        QTest::addColumn<QByteArray>("headerValue");
        QTest::addColumn<QByteArray>("expectedChecksum");
        QTest::addColumn<bool>("valid");

        const QByteArray body = QByteArray(70000, 'z') + "tail";
        const auto sha1 = checksumOf(body, CheckSums::Algorithm::SHA1);
        const auto md5 = checksumOf(body, CheckSums::Algorithm::MD5);
        const auto sha256 = checksumOf(body, CheckSums::Algorithm::SHA256);
        const auto sha3 = checksumOf(body, CheckSums::Algorithm::SHA3_256);
        const auto adler = checksumOf(body, CheckSums::Algorithm::ADLER32);

        QTest::newRow("SHA1") << QByteArrayLiteral("OC-Checksum") << "SHA1:" + sha1 << "SHA1:" + sha1 << true;
        QTest::newRow("SHA256") << QByteArrayLiteral("OC-Checksum") << "SHA256:" + sha256 << "SHA256:" + sha256 << true;
        QTest::newRow("SHA3-256") << QByteArrayLiteral("OC-Checksum") << "SHA3-256:" + sha3 << "SHA3-256:" + sha3 << true;
        QTest::newRow("MD5") << QByteArrayLiteral("OC-Checksum") << "MD5:" + md5 << "MD5:" + md5 << true;
        QTest::newRow("ADLER32") << QByteArrayLiteral("OC-Checksum") << "ADLER32:" + adler << "ADLER32:" + adler << true;
        // the best of several, as findBestChecksum picks it
        QTest::newRow("best of") << QByteArrayLiteral("OC-Checksum") << "ADLER32:" + adler + " SHA1:" + sha1 + " MD5:" + md5 << "SHA1:" + sha1 << true;
        QTest::newRow("Content-MD5") << QByteArrayLiteral("Content-MD5") << md5 << "MD5:" + md5 << true;

        QTest::newRow("SHA1 mismatch") << QByteArrayLiteral("OC-Checksum") << QByteArrayLiteral("SHA1:0000") << QByteArray() << false;
        QTest::newRow("ADLER32 mismatch") << QByteArrayLiteral("OC-Checksum") << QByteArrayLiteral("ADLER32:1") << QByteArray() << false;
        QTest::newRow("Content-MD5 mismatch") << QByteArrayLiteral("Content-MD5") << QByteArrayLiteral("ffff") << QByteArray() << false;
    }

    void testChecksumValidated()
    {
        QFETCH(QByteArray, headerName);
        QFETCH(QByteArray, headerValue);
        QFETCH(QByteArray, expectedChecksum);
        QFETCH(bool, valid);

        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        const QByteArray body = QByteArray(70000, 'z') + "tail";
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new ScriptedReply(op, request, fakeAm(account), 200, body, {{"ETag", "\"e\""}, {headerName, headerValue}});
        });

        Outcome outcome;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("f"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY(outcome.fdClosedAtCompletion);
        if (valid) {
            QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
            QCOMPARE(outcome.checksum, expectedChecksum);
            QCOMPARE(contents(path), body);
        } else {
            QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
            QVERIFY(!outcome.error.message.isEmpty());
            QCOMPARE(outcome.checksum, QByteArray());
            QCOMPARE(outcome.etag, QString());
        }
    }

    void testEmptyBodyIsValidated()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QByteArray checksum = "SHA1:" + checksumOf({}, CheckSums::Algorithm::SHA1);
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new ScriptedReply(op, request, fakeAm(account), 200, {}, {{"ETag", "\"e\""}, {"OC-Checksum", checksum}, {"Content-Length", "0"}});
        });

        Outcome outcome;
        Outcome outcome2;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("f"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(outcome.size, 0);
        QCOMPARE(outcome.checksum, checksum);

        // and a wrong one for the empty body fails
        checksum = QByteArrayLiteral("SHA1:0000");
        const auto [fd2, path2] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("f"), fd2, {}, QStringLiteral("t"), recorder(outcome2, fd2));
        QTRY_COMPARE(outcome2.calls, 1);
        QCOMPARE(outcome2.error.code, ErrorCode::CannotSynchronize);
        QVERIFY(outcome2.fdClosedAtCompletion);
    }

    void testBrokenReplies_data()
    {
        QTest::addColumn<QByteArray>("body");
        QTest::addColumn<QList<std::pair<QByteArray, QByteArray>>>("headers");
        QTest::newRow("short body") << QByteArrayLiteral("abc") << QList<std::pair<QByteArray, QByteArray>>{{"ETag", "\"e\""}, {"Content-Length", "10"}};
        QTest::newRow("no etag") << QByteArrayLiteral("abc") << QList<std::pair<QByteArray, QByteArray>>{};
        QTest::newRow("malformed checksum") << QByteArrayLiteral("abc") << QList<std::pair<QByteArray, QByteArray>>{{"ETag", "\"e\""}, {"OC-Checksum", "SHA1:"}};
    }

    void testBrokenReplies()
    {
        QFETCH(QByteArray, body);
        using Headers = QList<std::pair<QByteArray, QByteArray>>;
        QFETCH(Headers, headers);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new ScriptedReply(op, request, fakeAm(account), 200, body, headers);
        });
        Outcome outcome;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("f"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
        QVERIFY(outcome.fdClosedAtCompletion);
    }

    void testHttpErrors_data()
    {
        QTest::addColumn<int>("status");
        QTest::addColumn<ErrorCode>("expected");
        QTest::newRow("401") << 401 << ErrorCode::NotAuthenticated;
        QTest::newRow("403") << 403 << ErrorCode::NotPermitted;
        QTest::newRow("500") << 500 << ErrorCode::CannotSynchronize;
        QTest::newRow("503") << 503 << ErrorCode::ServerUnreachable;
    }

    void testHttpErrors()
    {
        QFETCH(int, status);
        QFETCH(ErrorCode, expected);
        FileInfo root;
        root.insert(QStringLiteral("f"), 10_B, 'a');
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        fakeAm(account)->errorPaths().insert(QStringLiteral("f"), status);
        Outcome outcome;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("f"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, expected);
        QVERIFY(outcome.fdClosedAtCompletion);
        // error bodies never land in the file
        QCOMPARE(contents(path), QByteArray());
    }

    void test404()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        Outcome outcome;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/missing"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::NoSuchItem);
        QVERIFY(outcome.fdClosedAtCompletion);
    }

    void testServerUnreachable()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            auto reply = new FakeErrorReply(op, request, fakeAm(account), 0);
            reply->setAttribute(QNetworkRequest::HttpStatusCodeAttribute, QVariant());
            reply->setError(QNetworkReply::HostNotFoundError, QStringLiteral("Host not found"));
            return reply;
        });
        Outcome outcome;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QVERIFY(outcome.fdClosedAtCompletion);
    }

    void testExpectedEtag()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        const QString etag = QString::fromUtf8(fakeAm(account)->currentRemoteState().find(QStringLiteral("A/a1"))->etag);
        Outcome outcome;
        Outcome outcome2;
        TransferManager manager;

        // quoted or not, a matching etag downloads
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, QLatin1Char('"') + etag + QLatin1Char('"'), QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(contents(path).size(), 4);

        // a different one fails before a byte is written
        const auto [fd2, path2] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd2, QStringLiteral("old-etag"), QStringLiteral("t"), recorder(outcome2, fd2));
        QTRY_COMPARE(outcome2.calls, 1);
        QCOMPARE(outcome2.error.code, ErrorCode::VersionConflict);
        QVERIFY(outcome2.fdClosedAtCompletion);
        QCOMPARE(contents(path2), QByteArray());
    }

    void testCancel()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        int requests = 0;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            ++requests;
            return new FakeHangingReply(op, request, fakeAm(account));
        });
        Outcome running;
        Outcome queued;
        TransferManager manager;
        manager.setMaxConcurrent(1);

        const auto [fd1, path1] = newDestination();
        const auto [fd2, path2] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd1, {}, QStringLiteral("running"), recorder(running, fd1));
        manager.download(account, account->davUrl(), QStringLiteral("A/a2"), fd2, {}, QStringLiteral("queued"), recorder(queued, fd2));
        QTRY_COMPARE(requests, 1);
        QCOMPARE(manager.runningCount(), 1);
        QCOMPARE(manager.queuedCount(), 1);

        // a queued transfer: no request is ever made
        manager.cancel(QStringLiteral("queued"));
        QCOMPARE(queued.calls, 1);
        QCOMPARE(queued.error.code, ErrorCode::Cancelled);
        QVERIFY(queued.fdClosedAtCompletion);
        QCOMPARE(manager.queuedCount(), 0);

        // a running one completes synchronously
        manager.cancel(QStringLiteral("running"));
        QCOMPARE(running.calls, 1);
        QCOMPARE(running.error.code, ErrorCode::Cancelled);
        QVERIFY(running.fdClosedAtCompletion);
        QCOMPARE(manager.runningCount(), 0);

        // unknown and repeated ids are no-ops
        manager.cancel(QStringLiteral("running"));
        manager.cancel(QStringLiteral("unknown"));
        QTest::qWait(50);
        QCOMPARE(running.calls, 1);
        QCOMPARE(queued.calls, 1);
        QCOMPARE(requests, 1);
    }

    void testTimeout()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(account));
        });
        Outcome outcome;
        TransferManager manager;
        manager.setTimeout(1s);
        QCOMPARE(manager.timeout(), 1s);
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTest::qWait(300);
        QCOMPARE(outcome.calls, 0);
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 5000);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QVERIFY(outcome.fdClosedAtCompletion);
    }

    void testConcurrencyCap()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        QList<QPointer<QNetworkReply>> replies;
        QStringList paths;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            auto reply = new FakeHangingReply(op, request, fakeAm(account));
            replies.append(reply);
            paths.append(request.url().path());
            return reply;
        });
        const QStringList files = {QStringLiteral("A/a1"), QStringLiteral("A/a2"), QStringLiteral("B/b1"), QStringLiteral("B/b2"), QStringLiteral("C/c1"),
            QStringLiteral("C/c2")};

        std::array<Outcome, 6> outcomes;
        TransferManager manager;
        QCOMPARE(manager.maxConcurrent(), 4);
        std::array<int, 6> fds;
        for (int i = 0; i < 6; ++i) {
            fds[i] = newDestination().first;
            manager.download(account, account->davUrl(), files[i], fds[i], {}, QString::number(i), recorder(outcomes[i], fds[i]));
        }
        QTRY_COMPARE(replies.size(), 4);
        QCOMPARE(manager.runningCount(), 4);
        QCOMPARE(manager.queuedCount(), 2);
        QTest::qWait(50);
        QCOMPARE(replies.size(), 4);

        // one ends (here: the connection drops): the first queued one starts, in order
        replies.first()->abort();
        QTRY_COMPARE(outcomes[0].calls, 1);
        QCOMPARE(outcomes[0].error.code, ErrorCode::ServerUnreachable);
        QTRY_COMPARE(replies.size(), 5);
        QVERIFY2(paths.last().endsWith(QStringLiteral("/C/c1")), qPrintable(paths.last()));
        QCOMPARE(manager.runningCount(), 4);
        QCOMPARE(manager.queuedCount(), 1);

        // abortAll ends every one exactly once, queued included, and starts nothing
        manager.abortAll({ErrorCode::ServerUnreachable, QStringLiteral("stopped"), {}});
        for (int i = 0; i < 6; ++i) {
            QCOMPARE(outcomes[i].calls, 1);
            QVERIFY(outcomes[i].fdClosedAtCompletion);
        }
        QCOMPARE(outcomes[5].error.message, QStringLiteral("stopped"));
        QTest::qWait(50);
        QCOMPARE(replies.size(), 5);
        QCOMPARE(manager.runningCount(), 0);
        QCOMPARE(manager.queuedCount(), 0);
    }

    void testUnusableDescriptors()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        Outcome invalid;
        Outcome readOnly;
        TransferManager manager;

        // invalid: completes synchronously
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), -1, {}, QStringLiteral("t"), recorder(invalid, -1));
        QCOMPARE(invalid.calls, 1);
        QCOMPARE(invalid.error.code, ErrorCode::CannotSynchronize);

        // read-only: the write fails, the descriptor is still closed
        const auto [writeFd, path] = newDestination();
        ::close(writeFd);
        const int readFd = ::open(QFile::encodeName(path).constData(), O_RDONLY);
        QVERIFY(readFd >= 0);
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), readFd, {}, QStringLiteral("t"), recorder(readOnly, readFd));
        QTRY_COMPARE(readOnly.calls, 1);
        QCOMPARE(readOnly.error.code, ErrorCode::CannotSynchronize);
        QVERIFY(readOnly.fdClosedAtCompletion);
    }

    void testCompletionMayReenter()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        Outcome second;
        TransferManager manager;
        const auto [fd1, path1] = newDestination();
        const auto [fd2, path2] = newDestination();
        int firstCalls = 0;
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd1, {}, QStringLiteral("1"),
            [&, fd2 = fd2](const Error &error, const QString &, qint64, qint64, const QByteArray &) {
                ++firstCalls;
                QVERIFY(!error);
                // start another from the completion
                manager.download(account, account->davUrl(), QStringLiteral("B/b1"), fd2, {}, QStringLiteral("2"), recorder(second, fd2));
            });
        QTRY_COMPARE(second.calls, 1);
        QCOMPARE(firstCalls, 1);
        QVERIFY2(!second.error, qPrintable(second.error.message));
        QCOMPARE(contents(path2).size(), 16);
    }

    void testDestructionCompletesPending()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(account));
        });
        Outcome running;
        Outcome queued;
        auto manager = std::make_unique<TransferManager>();
        manager->setMaxConcurrent(1);
        const auto [fd1, path1] = newDestination();
        const auto [fd2, path2] = newDestination();
        manager->download(account, account->davUrl(), QStringLiteral("A/a1"), fd1, {}, QStringLiteral("1"), recorder(running, fd1));
        manager->download(account, account->davUrl(), QStringLiteral("A/a2"), fd2, {}, QStringLiteral("2"), recorder(queued, fd2));
        QTest::qWait(20);
        manager.reset();
        QCOMPARE(running.calls, 1);
        QCOMPARE(running.error.code, ErrorCode::Cancelled);
        QVERIFY(running.fdClosedAtCompletion);
        QCOMPARE(queued.calls, 1);
        QCOMPARE(queued.error.code, ErrorCode::Cancelled);
        QVERIFY(queued.fdClosedAtCompletion);
        QTest::qWait(20);
    }

    // review round 1, defect 1: a cancelled transfer whose GET is parked in the JobQueue for a
    // credential refresh must neither be retried nor write anywhere once the refresh succeeds
    void testEndWhileParkedForCredentials_data()
    {
        QTest::addColumn<bool>("useAbortAll");
        QTest::newRow("cancel") << false;
        QTest::newRow("abortAll") << true;
    }

    void testEndWhileParkedForCredentials()
    {
        QFETCH(bool, useAbortAll);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        JobQueueGuard guard(account->jobQueue());
        int gets = 0;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!request.url().path().endsWith(QLatin1String("/A/a1"))) {
                return nullptr;
            }
            if (++gets == 1) {
                // a credential refresh starts while this request is in flight
                guard.block();
                return new FakeErrorReply(op, request, fakeAm(account), 401);
            }
            return nullptr;
        });

        Outcome outcome;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QCOMPARE(outcome.calls, 0);

        if (useAbortAll) {
            manager.abortAll({ErrorCode::ServerUnreachable, QStringLiteral("stopped"), {}});
        } else {
            manager.cancel(QStringLiteral("t"));
        }
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, useAbortAll ? ErrorCode::ServerUnreachable : ErrorCode::Cancelled);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(manager.runningCount(), 0);

        // the old descriptor number now belongs to another file
        const QString victimPath = _dir.filePath(QStringLiteral("victim%1").arg(_fileCounter));
        const int victim = ::open(QFile::encodeName(victimPath).constData(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        QVERIFY(victim >= 0);

        // the refresh succeeds at once: the parked job is gone, nothing is retried
        guard.unblock();
        QTest::qWait(200);
        ::close(victim);
        QCOMPARE(gets, 1);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(contents(victimPath), QByteArray());
        QCOMPARE(contents(path), QByteArray());
    }

    // review round 1, defect 3: a failed refresh drops the parked job without a signal;
    // round 2: the code depends on whether the account was signed out
    void testParkedAndCredentialsRejected_data()
    {
        QTest::addColumn<bool>("signedOut");
        QTest::addColumn<ErrorCode>("expected");
        QTest::newRow("transient refresh failure") << false << ErrorCode::ServerUnreachable;
        QTest::newRow("signed out") << true << ErrorCode::NotAuthenticated;
    }

    void testParkedAndCredentialsRejected()
    {
        QFETCH(bool, signedOut);
        QFETCH(ErrorCode, expected);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        auto credentials = account->credentials();
        bool reject = true;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (reject && request.url().path().endsWith(QLatin1String("/A/a1"))) {
                // the account's own guard blocks the JobQueue
                Q_EMIT credentials->authenticationStarted();
                return new FakeErrorReply(op, request, fakeAm(account), 401);
            }
            return nullptr;
        });

        Outcome outcome;
        Outcome next;
        TransferManager manager;
        manager.setMaxConcurrent(1);
        const auto [fd, path] = newDestination();
        const auto [fd2, path2] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        manager.download(account, account->davUrl(), QStringLiteral("B/b1"), fd2, {}, QStringLiteral("next"), recorder(next, fd2));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QCOMPARE(manager.queuedCount(), 1);

        // Account clears the JobQueue (aborting nothing: the reply finished), we end the download
        reject = false;
        if (signedOut) {
            // as Credentials::finishFailedRefresh: forgets the credentials, then fails
            static_cast<FakeCredentials *>(credentials)->setReady(false);
        }
        Q_EMIT credentials->authenticationFailed();
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, expected);
        QVERIFY(outcome.fdClosedAtCompletion);
        // the slot is free again
        QTRY_COMPARE(next.calls, 1);
        QVERIFY2(!next.error, qPrintable(next.error.message));
        QCOMPARE(contents(path2).size(), 16);
        QTest::qWait(50);
        QCOMPARE(outcome.calls, 1);
    }

    // review round 2, 1: a failed refresh attempt for some other request leaves a streaming download alone
    void testStreamingSurvivesFailedRefresh()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        const QByteArray body(1000, 's');
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new StreamingReply(op, request, fakeAm(account), body, 6, 100ms);
        });
        Outcome outcome;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTest::qWait(250);
        QCOMPARE(manager.runningCount(), 1);
        Q_EMIT account->credentials()->authenticationFailed();
        QCOMPARE(outcome.calls, 0);
        QCOMPARE(manager.runningCount(), 1);
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(contents(path), body);
    }

    // review round 2, 3: progress restarts the watchdog (a slow but moving download survives it)
    void testProgressRestartsWatchdog()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        const QByteArray body(100, 'p');
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            // ~3 s in all, progress every 300 ms
            return new StreamingReply(op, request, fakeAm(account), body, 10, 300ms);
        });
        Outcome outcome;
        TransferManager manager;
        manager.setTimeout(1s); // watchdog: 2 s without progress
        const auto [fd, path] = newDestination();
        QElapsedTimer timer;
        timer.start();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 10000);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QVERIFY(timer.elapsed() > 2500);
        QCOMPARE(contents(path), body);
    }

    // review round 2, 2: a parked job cancelled from inside another job's signal is gone before
    // the JobQueue can retry it, even when the refresh ends in that same call stack
    void testCancelParkedFromAnotherCompletion()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        auto am = fakeAm(account);
        JobQueueGuard guard(account->jobQueue());
        int parkedGets = 0;
        am->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (request.url().path().endsWith(QLatin1String("/B/b1"))) {
                if (++parkedGets == 1) {
                    guard.block();
                    return new FakeErrorReply(op, request, am, 401);
                }
                return nullptr;
            }
            // A: already sent when the queue blocks, answers later
            return new DelayedReply<FakeGetReply>(300ms, am->currentRemoteState(), op, request, am);
        });

        Outcome parked;
        Outcome first;
        TransferManager manager;
        const auto [fdA, pathA] = newDestination();
        const auto [fdB, pathB] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fdA, {}, QStringLiteral("A"),
            [&, fdA = fdA](const Error &error, const QString &etag, qint64 size, qint64 mtime, const QByteArray &checksum) {
                recorder(first, fdA)(error, etag, size, mtime, checksum);
                // B is parked: cancel it and let the refresh succeed, all inside A's finishedSignal
                QCOMPARE(account->jobQueue()->size(), size_t(1));
                manager.cancel(QStringLiteral("B"));
                guard.unblock();
            });
        manager.download(account, account->davUrl(), QStringLiteral("B/b1"), fdB, {}, QStringLiteral("B"), recorder(parked, fdB));
        QTRY_COMPARE(first.calls, 1);
        QVERIFY2(!first.error, qPrintable(first.error.message));
        QCOMPARE(parked.calls, 1);
        QCOMPARE(parked.error.code, ErrorCode::Cancelled);
        QTest::qWait(200);
        QCOMPARE(parkedGets, 1);
        QCOMPARE(parked.calls, 1);
        QCOMPARE(contents(pathB), QByteArray());
    }

    void testWatchdog_data()
    {
        QTest::addColumn<bool>("parkFor401");
        QTest::addColumn<bool>("clearQueue");
        QTest::addColumn<bool>("byWatchdog");
        QTest::addColumn<ErrorCode>("expected");
        // the refresh never ends: still waiting for credentials
        QTest::newRow("refresh hangs") << true << false << true << ErrorCode::NotAuthenticated;
        // the parked job is dropped: AbstractNetworkJob::abort() deletes a job held for a retry,
        // and the destroyed() handler reports it at once, long before the watchdog would
        QTest::newRow("job dropped") << true << true << false << ErrorCode::ServerUnreachable;
        // sent, and the reply never answers nor ends at the transfer timeout
        QTest::newRow("reply never ends") << false << false << true << ErrorCode::ServerUnreachable;
    }

    void testWatchdog()
    {
        QFETCH(bool, parkFor401);
        QFETCH(bool, clearQueue);
        QFETCH(bool, byWatchdog);
        QFETCH(ErrorCode, expected);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        JobQueueGuard guard(account->jobQueue());
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!parkFor401) {
                return new StuckReply(op, request, fakeAm(account));
            }
            guard.block();
            return new FakeErrorReply(op, request, fakeAm(account), 401);
        });

        Outcome outcome;
        TransferManager manager;
        manager.setTimeout(1s);
        QCOMPARE(watchdogInterval(1s), 2000ms);
        const auto [fd, path] = newDestination();
        QElapsedTimer timer;
        timer.start();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        if (parkFor401) {
            QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        }
        if (clearQueue) {
            guard.clear();
        }
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 5000);
        if (byWatchdog) {
            QVERIFY(timer.elapsed() >= 1900);
        } else {
            QVERIFY2(timer.elapsed() < 1000, qPrintable(QString::number(timer.elapsed())));
        }
        QCOMPARE(outcome.error.code, expected);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(manager.runningCount(), 0);
        // and nothing more arrives
        QTest::qWait(100);
        QCOMPARE(outcome.calls, 1);
    }

    // review round 1, defect 2: NoError is not success
    void testRedirectIsNoSuccess_data()
    {
        QTest::addColumn<QList<std::pair<QByteArray, QByteArray>>>("headers");
        QTest::addColumn<bool>("withTarget");
        const std::pair<QByteArray, QByteArray> location = {"Location", "https://login.example.com/"};
        QTest::newRow("Content-Length 0") << QList<std::pair<QByteArray, QByteArray>>{location, {"Content-Length", "0"}} << false;
        QTest::newRow("no Content-Length") << QList<std::pair<QByteArray, QByteArray>>{location} << false;
        QTest::newRow("with etag") << QList<std::pair<QByteArray, QByteArray>>{location, {"ETag", "\"e\""}, {"Content-Length", "0"}} << false;
        QTest::newRow("redirect target") << QList<std::pair<QByteArray, QByteArray>>{location, {"Content-Length", "0"}} << true;
    }

    void testRedirectIsNoSuccess()
    {
        using Headers = QList<std::pair<QByteArray, QByteArray>>;
        QFETCH(Headers, headers);
        QFETCH(bool, withTarget);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            auto reply = new ScriptedReply(op, request, fakeAm(account), 302, {}, headers);
            if (withTarget) {
                reply->setAttribute(QNetworkRequest::RedirectionTargetAttribute, QUrl(QStringLiteral("https://login.example.com/")));
            }
            return reply;
        });
        Outcome outcome;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QVERIFY2(outcome.error.message.contains(QLatin1String("302")), qPrintable(outcome.error.message));
        QCOMPARE(outcome.etag, QString());
        QVERIFY(outcome.fdClosedAtCompletion);
    }

    // review round 1, defect 4: "a completion may destroy the manager"
    void testCompletionDestroysManager_data()
    {
        QTest::addColumn<QString>("how");
        QTest::newRow("finished") << QStringLiteral("finished");
        QTest::newRow("failed") << QStringLiteral("failed");
        QTest::newRow("cancel") << QStringLiteral("cancel");
    }

    void testCompletionDestroysManager()
    {
        QFETCH(QString, how);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        if (how == QLatin1String("failed")) {
            fakeAm(account)->errorPaths().insert(QStringLiteral("A/a1"), 500);
        }
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            // the others hang
            if (!request.url().path().endsWith(QLatin1String("/A/a1")) || how == QLatin1String("cancel")) {
                return new FakeHangingReply(op, request, fakeAm(account));
            }
            return nullptr;
        });

        std::array<Outcome, 3> others;
        QPointer<TransferManager> manager = new TransferManager;
        manager->setMaxConcurrent(2);
        const auto [fd, path] = newDestination();
        std::array<int, 3> otherFds;
        int calls = 0;
        manager->download(account, account->davUrl(), QStringLiteral("A/a1"), fd, {}, QStringLiteral("first"),
            [&](const Error &, const QString &, qint64, qint64, const QByteArray &) {
                ++calls;
                delete manager.data();
            });
        // one more running, two queued
        const QStringList files = {QStringLiteral("A/a2"), QStringLiteral("B/b1"), QStringLiteral("B/b2")};
        for (int i = 0; i < 3; ++i) {
            otherFds[i] = newDestination().first;
            manager->download(account, account->davUrl(), files[i], otherFds[i], {}, files[i], recorder(others[i], otherFds[i]));
        }
        if (how == QLatin1String("cancel")) {
            QTest::qWait(20);
            manager->cancel(QStringLiteral("first"));
        }
        QTRY_VERIFY(!manager);
        QCOMPARE(calls, 1);
        for (const auto &other : others) {
            QCOMPARE(other.calls, 1);
            QCOMPARE(other.error.code, ErrorCode::Cancelled);
            QVERIFY(other.fdClosedAtCompletion);
        }
        // the deferred deletions of the jobs run without touching the manager
        QTest::qWait(50);
        QCOMPARE(calls, 1);
    }

    void testLargeChunkedDownloadChecksums_data()
    {
        QTest::addColumn<int>("algorithm");
        QTest::newRow("ADLER32") << int(CheckSums::Algorithm::ADLER32);
        QTest::newRow("SHA1") << int(CheckSums::Algorithm::SHA1);
        QTest::newRow("MD5") << int(CheckSums::Algorithm::MD5);
        QTest::newRow("SHA256") << int(CheckSums::Algorithm::SHA256);
    }

    // multi-MB body in odd-sized pieces: the incremental checksum must equal the one libsync computes over the written file
    void testLargeChunkedDownloadChecksums()
    {
        QFETCH(int, algorithm);
        const auto type = static_cast<CheckSums::Algorithm>(algorithm);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QByteArray body(5 * 1024 * 1024 + 123, Qt::Uninitialized);
        quint32 state = 12345;
        for (auto &c : body) {
            state = state * 1664525u + 1013904223u;
            c = static_cast<char>(state >> 24);
        }
        const QByteArray expected = CheckSums::toQString(type).toUtf8() + ":" + checksumOf(body, type);

        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new ChunkedReply(op, request, fakeAm(account), body, 7919, {{"OC-Checksum", expected}});
        });
        Outcome outcome;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("big"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 60000);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(outcome.size, body.size());
        QCOMPARE(outcome.checksum, expected);
        QCOMPARE(outcome.etag, QStringLiteral("chunked"));

        QFile written(path);
        QVERIFY(written.open(QIODevice::ReadOnly));
        QCOMPARE(written.size(), body.size());
        QCOMPARE(ComputeChecksum::computeNow(&written, type), checksumOf(body, type));
        written.seek(0);
        QVERIFY(written.readAll() == body);
    }

    void testChecksumHeaderSpelling_data()
    {
        QTest::addColumn<QByteArray>("headerValue");

        const QByteArray body = "checksum spelling";
        const QByteArray sha1 = checksumOf(body, CheckSums::Algorithm::SHA1);
        QTest::newRow("canonical") << "SHA1:" + sha1;
        QTest::newRow("lowercase algorithm") << "sha1:" + sha1;
        QTest::newRow("mixed case algorithm") << "Sha1:" + sha1;
        QTest::newRow("uppercase hex") << "SHA1:" + sha1.toUpper();
        QTest::newRow("lowercase algorithm, uppercase hex") << "sha1:" + sha1.toUpper();
        QTest::newRow("unknown algorithm") << "FOO:" + sha1;
        QTest::newRow("no colon") << sha1;
    }

    // Pins what the transfer manager does with unusual spellings and checks that it agrees with libsync's
    // ValidateChecksumHeader (the verdict of the propagator) for each.
    void testChecksumHeaderSpelling()
    {
        QFETCH(QByteArray, headerValue);
        const QByteArray body = "checksum spelling";

        // libsync's verdict, through the same findBestChecksum the propagator uses
        const QByteArray best = findBestChecksum(headerValue);
        bool libsyncAccepts = false;
        if (!best.isEmpty()) {
            ValidateChecksumHeader validator;
            QSignalSpy validated(&validator, &ValidateChecksumHeader::validated);
            QSignalSpy failed(&validator, &ValidateChecksumHeader::validationFailed);
            auto buffer = std::make_unique<QBuffer>();
            buffer->setData(body);
            buffer->open(QIODevice::ReadOnly);
            validator.start(std::move(buffer), best);
            QTRY_VERIFY(validated.count() + failed.count() > 0);
            libsyncAccepts = validated.count() == 1;
        }

        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new ScriptedReply(op, request, fakeAm(account), 200, body, {{"ETag", "\"e\""}, {"OC-Checksum", headerValue}});
        });
        Outcome outcome;
        TransferManager manager;
        const auto [fd, path] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("f"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY(outcome.fdClosedAtCompletion);

        const bool accepted = !outcome.error;
        const QByteArray spelling = QTest::currentDataTag();
        // as-is: the algorithm name is case-insensitive; uppercase hex is a mismatch (a byte comparison, as in libsync);
        // a header findBestChecksum can't read is ignored, so the body is accepted unvalidated, as the propagator does
        const bool expectAccepted = spelling != "uppercase hex" && spelling != "lowercase algorithm, uppercase hex";
        QCOMPARE(accepted, expectAccepted);
        QCOMPARE(accepted, best.isEmpty() || libsyncAccepts);
        if (accepted) {
            QCOMPARE(outcome.checksum, best);
            QCOMPARE(contents(path), body);
        } else {
            QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
            QCOMPARE(outcome.checksum, QByteArray());
        }
    }

    // cap 2, ten transfers; cancels of queued and running ones and completions in mixed order:
    // never more than two live requests, queued ones start strictly in FIFO order, every completion exactly once
    void testConcurrencyCapWithMixedOrdering()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QList<QPointer<GatedReply>> replies;
        QStringList started;
        const auto live = [&] {
            int n = 0;
            for (const auto &reply : replies) {
                if (reply && !reply->isFinished()) {
                    ++n;
                }
            }
            return n;
        };
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            auto reply = new GatedReply(op, request, fakeAm(account));
            replies.append(reply);
            started.append(request.url().path().section(QLatin1Char('/'), -1));
            return reply;
        });

        constexpr int count = 10;
        std::array<Outcome, count> outcomes;
        TransferManager manager;
        manager.setMaxConcurrent(2);
        for (int i = 0; i < count; ++i) {
            const int fd = newDestination().first;
            manager.download(account, account->davUrl(), QStringLiteral("f%1").arg(i), fd, {}, QStringLiteral("t%1").arg(i), recorder(outcomes[i], fd));
        }
        const auto check = [&](int running, int queued) {
            QCOMPARE(manager.runningCount(), running);
            QCOMPARE(manager.queuedCount(), queued);
            QVERIFY(live() <= manager.maxConcurrent());
        };
        QTRY_COMPARE(started.size(), 2);
        QCOMPARE(started, (QStringList{"f0", "f1"}));
        check(2, 8);

        // cancel a queued one (f3): nothing starts, it never will
        manager.cancel(QStringLiteral("t3"));
        QCOMPARE(outcomes[3].calls, 1);
        QCOMPARE(outcomes[3].error.code, ErrorCode::Cancelled);
        QVERIFY(outcomes[3].fdClosedAtCompletion);
        check(2, 7);
        QTest::qWait(20);
        QCOMPARE(started.size(), 2);

        // complete the second running one (f1): f2 takes its slot
        replies[1]->release();
        QTRY_COMPARE(outcomes[1].calls, 1);
        QVERIFY2(!outcomes[1].error, qPrintable(outcomes[1].error.message));
        QTRY_COMPARE(started.size(), 3);
        QCOMPARE(started.last(), QStringLiteral("f2"));
        check(2, 6);

        // cancel a running one (f0): f4 (f3 is gone) takes the slot
        manager.cancel(QStringLiteral("t0"));
        QCOMPARE(outcomes[0].error.code, ErrorCode::Cancelled);
        QTRY_COMPARE(started.size(), 4);
        QCOMPARE(started.last(), QStringLiteral("f4"));
        check(2, 5);

        // cancel two queued ones (f5, f7) and complete f2: f6 starts
        manager.cancel(QStringLiteral("t5"));
        manager.cancel(QStringLiteral("t7"));
        check(2, 3);
        QCOMPARE(started.size(), 4);
        replies[2]->release();
        QTRY_COMPARE(outcomes[2].calls, 1);
        QTRY_COMPARE(started.size(), 5);
        QCOMPARE(started.last(), QStringLiteral("f6"));
        check(2, 2);

        // raising the cap starts the queued ones in order, lowering it afterwards starts nothing new
        manager.setMaxConcurrent(3);
        QTRY_COMPARE(started.size(), 6);
        QCOMPARE(started.last(), QStringLiteral("f8"));
        check(3, 1);
        manager.setMaxConcurrent(1);
        QTest::qWait(20);
        QCOMPARE(started.size(), 6);
        QCOMPARE(manager.runningCount(), 3);

        // drain: release whatever runs until nothing is left; f9 starts only after a slot frees
        for (int round = 0; round < 10 && (manager.runningCount() || manager.queuedCount()); ++round) {
            for (const auto &reply : replies) {
                if (reply && !reply->isFinished()) {
                    reply->release();
                    break;
                }
            }
            QTest::qWait(20);
            QVERIFY(live() <= 3);
        }
        QTRY_COMPARE(manager.runningCount() + manager.queuedCount(), 0);
        QCOMPARE(started, (QStringList{"f0", "f1", "f2", "f4", "f6", "f8", "f9"}));
        for (int i = 0; i < count; ++i) {
            QCOMPARE(outcomes[i].calls, 1);
            QVERIFY(outcomes[i].fdClosedAtCompletion);
        }
        for (int i : {0, 3, 5, 7}) {
            QCOMPARE(outcomes[i].error.code, ErrorCode::Cancelled);
        }
        for (int i : {1, 2, 4, 6, 8, 9}) {
            QVERIFY2(!outcomes[i].error, qPrintable(QStringLiteral("%1: %2").arg(i).arg(outcomes[i].error.message)));
        }
    }

    void testFakeAmIfMatchSpellings()
    {
        FileInfo root;
        root.insert(QStringLiteral("f"), 10_B, 'a');
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        auto am = fakeAm(account);
        am->setHonourIfMatch(true);
        // a successful PUT changes the etag: each case reads the current one
        const auto currentEtag = [&] { return am->currentRemoteState().find(QStringLiteral("f"))->etag; };

        const auto put = [&](const QByteArray &ifMatch) {
            QNetworkRequest request(Utility::concatUrlPath(account->davUrl(), QStringLiteral("f")));
            request.setRawHeader("If-Match", ifMatch);
            auto reply = am->put(request, QByteArrayLiteral("bbbb"));
            if (!QTest::qWaitFor([&] { return reply->isFinished(); }, 5s)) {
                return -1;
            }
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            reply->deleteLater();
            return status;
        };
        // as-is: quotes are optional and surrounding blanks are ignored
        QCOMPARE(put(currentEtag()), 200);
        QCOMPARE(put('"' + currentEtag() + '"'), 200);
        QCOMPARE(put("  \"" + currentEtag() + "\"  "), 200);
        // a weak etag: Utility::normalizeEtag drops the W/ prefix, so the fake treats it as the strong one
        QCOMPARE(put("W/\"" + currentEtag() + "\""), 200);
        QCOMPARE(put("W/\"nope\""), 412);
        QCOMPARE(put("\"nope\""), 412);
        QCOMPARE(put(QByteArrayLiteral("nope")), 412);
        // a prefix is not a match
        QByteArray etag = currentEtag();
        QCOMPARE(put('"' + etag.left(etag.size() - 1) + '"'), 412);
        // a list of etags is not parsed: only the whole value is compared
        etag = currentEtag();
        QCOMPARE(put('"' + etag + "\", \"other\""), 412);
        // a refused PUT leaves the etag alone
        QCOMPARE(currentEtag(), etag);
    }

    void testFakeAmHonoursIfMatchWhenAsked()
    {
        // the FakeAM switch for later upload tests; off by default
        FileInfo root;
        root.insert(QStringLiteral("f"), 10_B, 'a');
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        auto am = fakeAm(account);
        QVERIFY(!am->honourIfMatch());

        const auto put = [&](const QString &name, const QByteArray &ifMatch) {
            QNetworkRequest request(Utility::concatUrlPath(account->davUrl(), name));
            if (!ifMatch.isNull()) {
                request.setRawHeader("If-Match", ifMatch);
            }
            auto reply = am->put(request, QByteArrayLiteral("bbbb"));
            if (!QTest::qWaitFor([&] { return reply->isFinished(); }, 5s)) {
                return -1;
            }
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            reply->deleteLater();
            return status;
        };

        QCOMPARE(put(QStringLiteral("f"), "\"mismatch\""), 200);
        am->setHonourIfMatch(true);
        const QByteArray current = am->currentRemoteState().find(QStringLiteral("f"))->etag;
        QCOMPARE(put(QStringLiteral("f"), "\"mismatch\""), 412);
        QCOMPARE(put(QStringLiteral("new"), "\"anything\""), 412);
        QCOMPARE(put(QStringLiteral("new"), "*"), 412);
        QVERIFY(!am->currentRemoteState().find(QStringLiteral("new")));
        QCOMPARE(put(QStringLiteral("f"), '"' + current + '"'), 200);
        QCOMPARE(put(QStringLiteral("f"), "*"), 200);
        QCOMPARE(put(QStringLiteral("other"), QByteArray()), 200);
    }

    // uploads

    void testUploadCreatesFile()
    {
        FileInfo root;
        root.mkdir(QStringLiteral("dir"));
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        auto am = fakeAm(account);
        QList<SeenPut> puts;
        am->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) -> QNetworkReply * {
            if (isPut(op, request)) {
                puts.append(seePut(request, body));
            }
            return nullptr;
        });

        UploadOutcome outcome;
        TransferManager manager;
        QList<std::tuple<QString, qint64, qint64>> progress;
        connect(&manager, &TransferManager::progress, this, [&](const QString &id, qint64 done, qint64 total) { progress.append({id, done, total}); });

        const QByteArray content(100, 'u');
        const auto [fd, path] = newSource(content);
        QVERIFY(fd >= 0);
        manager.upload(account, account->davUrl(), QStringLiteral("dir/new.txt"), fd, 1700000000, std::nullopt, QStringLiteral("t1"), uploadRecorder(outcome, fd));
        QCOMPARE(outcome.calls, 0);
        QCOMPARE(manager.runningCount(), 1);
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(outcome.httpStatus, 200);

        const auto *info = am->currentRemoteState().find(QStringLiteral("dir/new.txt"));
        QVERIFY(info);
        QCOMPARE(info->contentSize, 100);
        QCOMPARE(info->contentChar, 'u');
        QCOMPARE(info->lastModifiedInSecondsUTC(), 1700000000);
        QCOMPARE(outcome.etag, Utility::normalizeEtag(QString::fromUtf8(info->etag)));
        QVERIFY(!outcome.etag.isEmpty());
        QCOMPARE(outcome.fileId, QString::fromUtf8(info->fileId));
        QVERIFY(!outcome.fileId.isEmpty());

        QCOMPARE(puts.size(), 1);
        const auto &request = puts.first().request;
        QVERIFY(request.url().path().endsWith(QLatin1String("/dir/new.txt")));
        QCOMPARE(puts.first().body, content);
        // a new file: no If-Match
        QVERIFY(!request.hasRawHeader("If-Match"));
        QCOMPARE(request.rawHeader("X-OC-Mtime"), QByteArrayLiteral("1700000000"));
        QCOMPARE(request.rawHeader("Content-Type"), QByteArrayLiteral("application/octet-stream"));
        // the test account prefers the dummy checksum
        QCOMPARE(request.rawHeader("OC-Checksum"), QByteArrayLiteral("DUMMY_FOR_TESTS:0x1"));

        QVERIFY(!progress.isEmpty());
        QCOMPARE(progress.last(), std::make_tuple(QStringLiteral("t1"), qint64(100), qint64(100)));
        QCOMPARE(manager.runningCount(), 0);
        QTest::qWait(20);
        QCOMPARE(outcome.calls, 1);
    }

    void testUploadHeaders_data()
    {
        QTest::addColumn<bool>("withIfMatch");
        QTest::addColumn<QString>("ifMatch");
        QTest::addColumn<qint64>("mtime");
        QTest::addColumn<QByteArray>("expectedIfMatch");
        QTest::addColumn<QByteArray>("expectedMtime");

        QTest::newRow("no If-Match") << false << QString() << qint64(1700000000) << QByteArray() << QByteArrayLiteral("1700000000");
        QTest::newRow("empty If-Match is none") << true << QString() << qint64(1700000000) << QByteArray() << QByteArrayLiteral("1700000000");
        QTest::newRow("bare etag") << true << QStringLiteral("abc") << qint64(1) << QByteArrayLiteral("\"abc\"") << QByteArrayLiteral("1");
        QTest::newRow("quoted etag") << true << QStringLiteral("\"abc\"") << qint64(1) << QByteArrayLiteral("\"abc\"") << QByteArrayLiteral("1");
        QTest::newRow("weak etag") << true << QStringLiteral("W/\"abc\"") << qint64(1) << QByteArrayLiteral("\"abc\"") << QByteArrayLiteral("1");
        QTest::newRow("any") << true << QStringLiteral("*") << qint64(1) << QByteArrayLiteral("*") << QByteArrayLiteral("1");
        QTest::newRow("mtime 0 is not sent") << false << QString() << qint64(0) << QByteArray() << QByteArray();
        QTest::newRow("negative mtime is not sent") << true << QStringLiteral("e") << qint64(-5) << QByteArrayLiteral("\"e\"") << QByteArray();
    }

    void testUploadHeaders()
    {
        QFETCH(bool, withIfMatch);
        QFETCH(QString, ifMatch);
        QFETCH(qint64, mtime);
        QFETCH(QByteArray, expectedIfMatch);
        QFETCH(QByteArray, expectedMtime);

        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QList<SeenPut> puts;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) -> QNetworkReply * {
            puts.append(seePut(request, body));
            return new ScriptedReply(op, request, fakeAm(account), 201, {}, {{"ETag", "\"e1\""}, {"OC-FileId", "00000042ocid"}});
        });
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource("abc");
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, mtime, withIfMatch ? std::optional<QString>(ifMatch) : std::nullopt,
            QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(outcome.etag, QStringLiteral("e1"));
        QCOMPARE(outcome.fileId, QStringLiteral("00000042ocid"));
        QCOMPARE(outcome.httpStatus, 201);
        QVERIFY(outcome.fdClosedAtCompletion);

        QCOMPARE(puts.size(), 1);
        const auto &request = puts.first().request;
        QCOMPARE(request.hasRawHeader("If-Match"), !expectedIfMatch.isNull());
        QCOMPARE(request.rawHeader("If-Match"), expectedIfMatch);
        QCOMPARE(request.hasRawHeader("X-OC-Mtime"), !expectedMtime.isNull());
        QCOMPARE(request.rawHeader("X-OC-Mtime"), expectedMtime);
        QCOMPARE(puts.first().body, QByteArrayLiteral("abc"));
    }

    void testUploadChecksum_data()
    {
        QTest::addColumn<int>("algorithm");
        QTest::newRow("SHA1") << int(CheckSums::Algorithm::SHA1);
        QTest::newRow("MD5") << int(CheckSums::Algorithm::MD5);
        QTest::newRow("SHA256") << int(CheckSums::Algorithm::SHA256);
        QTest::newRow("ADLER32") << int(CheckSums::Algorithm::ADLER32);
        QTest::newRow("DUMMY_FOR_TESTS") << int(CheckSums::Algorithm::DUMMY_FOR_TESTS);
    }

    // several read chunks and an odd tail: the header carries the checksum libsync computes over the file
    void testUploadChecksum()
    {
        QFETCH(int, algorithm);
        const auto type = static_cast<CheckSums::Algorithm>(algorithm);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QVERIFY(setChecksumType(account, type));
        QList<SeenPut> puts;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) -> QNetworkReply * {
            puts.append(seePut(request, body));
            return new ScriptedReply(op, request, fakeAm(account), 201, {}, {{"ETag", "\"e\""}});
        });

        const QByteArray content = pseudoRandom(1024 * 1024 + 123);
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource(content);
        manager.upload(account, account->davUrl(), QStringLiteral("big.bin"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 30000);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QVERIFY(outcome.fdClosedAtCompletion);

        QCOMPARE(puts.size(), 1);
        QVERIFY(puts.first().body == content);
        const QByteArray header = puts.first().request.rawHeader("OC-Checksum");
        QCOMPARE(header, CheckSums::toQString(type).toUtf8() + ':' + checksumOf(content, type));
        QCOMPARE(header, ChecksumHeader(type, ComputeChecksum::computeNowOnFile(path, type)).makeChecksumHeader());
    }

    void testNoChecksumForUnknownType()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        auto capabilities = TestUtils::testCapabilities();
        capabilities.insert(QStringLiteral("checksums"),
            QVariantMap{{QStringLiteral("preferredUploadType"), QStringLiteral("FOO")}, {QStringLiteral("supportedTypes"), QVariantList{}}});
        account->setCapabilities({account->url(), capabilities});
        QCOMPARE(static_cast<int>(account->capabilities().uploadChecksumType()), static_cast<int>(CheckSums::Algorithm::PARSE_ERROR));
        QList<SeenPut> puts;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) -> QNetworkReply * {
            puts.append(seePut(request, body));
            return new ScriptedReply(op, request, fakeAm(account), 201, {}, {{"ETag", "\"e\""}});
        });
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource("data");
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(puts.size(), 1);
        QVERIFY(!puts.first().request.hasRawHeader("OC-Checksum"));
        QCOMPARE(puts.first().body, QByteArrayLiteral("data"));
    }

    // the whole file is sent and hashed, whatever the descriptor's offset
    void testUploadIgnoresDescriptorOffset()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QVERIFY(setChecksumType(account, CheckSums::Algorithm::SHA1));
        QList<SeenPut> puts;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) -> QNetworkReply * {
            puts.append(seePut(request, body));
            return new ScriptedReply(op, request, fakeAm(account), 201, {}, {{"ETag", "\"e\""}});
        });
        const QByteArray content = QByteArrayLiteral("0123456789").repeated(1000);
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource(content);
        QCOMPARE(::lseek(fd, 4321, SEEK_SET), off_t(4321));
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(puts.size(), 1);
        QVERIFY(puts.first().body == content);
        QCOMPARE(puts.first().request.rawHeader("OC-Checksum"), "SHA1:" + checksumOf(content, CheckSums::Algorithm::SHA1));
    }

    void testUploadIfMatch()
    {
        FileInfo root;
        root.insert(QStringLiteral("f"), 10_B, 'a');
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        auto am = fakeAm(account);
        am->setHonourIfMatch(true);
        TransferManager manager;
        const auto remote = [&] { return am->currentRemoteState().find(QStringLiteral("f")); };
        const QString originalEtag = QString::fromUtf8(remote()->etag);

        const auto upload = [&](const QString &name, const QByteArray &content, std::optional<QString> ifMatch) {
            UploadOutcome outcome;
            const auto [fd, path] = newSource(content);
            manager.upload(account, account->davUrl(), name, fd, 1, ifMatch, QStringLiteral("t"), uploadRecorder(outcome, fd));
            if (!QTest::qWaitFor([&] { return outcome.calls > 0; }, 5s)) {
                outcome.calls = -1;
            }
            QTest::qWait(10);
            return outcome;
        };

        // a stale base: 412, nothing written
        auto outcome = upload(QStringLiteral("f"), QByteArray(20, 'b'), QStringLiteral("\"stale\""));
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::VersionConflict);
        QCOMPARE(outcome.httpStatus, 412);
        QCOMPARE(outcome.etag, QString());
        QCOMPARE(outcome.fileId, QString());
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(remote()->contentSize, 10);
        QCOMPARE(QString::fromUtf8(remote()->etag), originalEtag);

        // the current base: replaced, with a new etag
        outcome = upload(QStringLiteral("f"), QByteArray(20, 'b'), originalEtag);
        QCOMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(remote()->contentSize, 20);
        QCOMPARE(remote()->contentChar, 'b');
        QVERIFY(outcome.etag != originalEtag);
        QCOMPARE(outcome.etag, QString::fromUtf8(remote()->etag));
        QCOMPARE(outcome.fileId, QString::fromUtf8(remote()->fileId));

        // the old base is stale now
        outcome = upload(QStringLiteral("f"), QByteArray(30, 'c'), originalEtag);
        QCOMPARE(outcome.error.code, ErrorCode::VersionConflict);
        QCOMPARE(remote()->contentSize, 20);

        // without If-Match the server's version is overwritten
        outcome = upload(QStringLiteral("f"), QByteArray(5, 'd'), std::nullopt);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(remote()->contentSize, 5);
        QCOMPARE(remote()->contentChar, 'd');

        // If-Match on a file deleted remotely fails as a conflict too (plan §4.7 row 5)
        outcome = upload(QStringLiteral("gone"), QByteArray(5, 'e'), QStringLiteral("whatever"));
        QCOMPARE(outcome.error.code, ErrorCode::VersionConflict);
        QVERIFY(!am->currentRemoteState().find(QStringLiteral("gone")));
    }

    void testUploadIfNoneMatchAny()
    {
        FileInfo root;
        root.insert(QStringLiteral("f"), 10_B, 'a');
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        auto am = fakeAm(account);
        // the fake server does not know If-None-Match: as a server does it, a taken name gets 412
        QList<QByteArray> ifNoneMatch;
        am->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (op == QNetworkAccessManager::PutOperation) {
                ifNoneMatch.append(request.rawHeader("If-None-Match"));
                if (request.rawHeader("If-None-Match") == "*" && am->currentRemoteState().find(getFilePathFromUrl(request.url()))) {
                    return new FakeErrorReply(op, request, am, 412);
                }
            }
            return nullptr;
        });
        TransferManager manager;
        const auto upload = [&](const QString &name, const QByteArray &content, std::optional<QString> ifMatch, bool ifNoneMatchAny) {
            UploadOutcome outcome;
            const auto [fd, path] = newSource(content);
            manager.upload(account, account->davUrl(), name, fd, 1, ifMatch, ifNoneMatchAny, QStringLiteral("t"), uploadRecorder(outcome, fd));
            if (!QTest::qWaitFor([&] { return outcome.calls > 0; }, 5s)) {
                outcome.calls = -1;
            }
            QTest::qWait(10);
            return outcome;
        };

        // a free name: created
        auto outcome = upload(QStringLiteral("new"), QByteArray(4, 'n'), std::nullopt, true);
        QCOMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(ifNoneMatch.last(), QByteArrayLiteral("*"));
        QCOMPARE(am->currentRemoteState().find(QStringLiteral("new"))->contentChar, 'n');

        // a taken name: 412, nothing overwritten
        outcome = upload(QStringLiteral("f"), QByteArray(4, 'x'), std::nullopt, true);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::VersionConflict);
        QCOMPARE(outcome.httpStatus, 412);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(am->currentRemoteState().find(QStringLiteral("f"))->contentChar, 'a');

        // without it, no header (and the four-argument form sends none either)
        outcome = upload(QStringLiteral("other"), QByteArray(4, 'o'), std::nullopt, false);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QVERIFY(ifNoneMatch.last().isEmpty());

        // both conditions: refused at once, the descriptor closed
        const int puts = ifNoneMatch.size();
        UploadOutcome both;
        const auto [fd, path] = newSource(QByteArray(4, 'b'));
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, QStringLiteral("\"etag\""), true, QStringLiteral("t"), uploadRecorder(both, fd));
        QCOMPARE(both.calls, 1);
        QCOMPARE(both.error.code, ErrorCode::CannotSynchronize);
        QVERIFY(both.fdClosedAtCompletion);
        QTest::qWait(10);
        QCOMPARE(ifNoneMatch.size(), puts);
    }

    void testUploadHttpErrors_data()
    {
        QTest::addColumn<int>("status");
        QTest::addColumn<ErrorCode>("expected");
        QTest::newRow("401") << 401 << ErrorCode::NotAuthenticated;
        QTest::newRow("403") << 403 << ErrorCode::NotPermitted;
        QTest::newRow("404") << 404 << ErrorCode::NoSuchItem;
        QTest::newRow("409") << 409 << ErrorCode::NoSuchItem;
        QTest::newRow("412") << 412 << ErrorCode::VersionConflict;
        QTest::newRow("413") << 413 << ErrorCode::CannotSynchronize;
        QTest::newRow("423") << 423 << ErrorCode::CannotSynchronize;
        QTest::newRow("500") << 500 << ErrorCode::CannotSynchronize;
        QTest::newRow("503") << 503 << ErrorCode::ServerUnreachable;
        QTest::newRow("507") << 507 << ErrorCode::InsufficientQuota;
    }

    void testUploadHttpErrors()
    {
        QFETCH(int, status);
        QFETCH(ErrorCode, expected);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        fakeAm(account)->errorPaths().insert(QStringLiteral("f"), status);
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource("data");
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, expected);
        QVERIFY(!outcome.error.message.isEmpty());
        QCOMPARE(outcome.httpStatus, status);
        QCOMPARE(outcome.etag, QString());
        QCOMPARE(outcome.fileId, QString());
        QVERIFY(outcome.fdClosedAtCompletion);
        QVERIFY(!fakeAm(account)->currentRemoteState().find(QStringLiteral("f")));
        QTest::qWait(20);
        QCOMPARE(outcome.calls, 1);
    }

    void testUploadServerUnreachable()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            auto reply = new FakeErrorReply(op, request, fakeAm(account), 0);
            reply->setAttribute(QNetworkRequest::HttpStatusCodeAttribute, QVariant());
            reply->setError(QNetworkReply::HostNotFoundError, QStringLiteral("Host not found"));
            return reply;
        });
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource("data");
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QCOMPARE(outcome.httpStatus, 0);
        QVERIFY(outcome.fdClosedAtCompletion);
    }

    void testUploadReplyHeaders_data()
    {
        using Headers = QList<std::pair<QByteArray, QByteArray>>;
        QTest::addColumn<int>("status");
        QTest::addColumn<Headers>("headers");
        QTest::addColumn<bool>("success");
        QTest::addColumn<QString>("etag");
        QTest::addColumn<QString>("fileId");
        QTest::newRow("no etag") << 201 << Headers{{"OC-FileId", "id"}} << false << QString() << QString();
        QTest::newRow("empty etag") << 200 << Headers{{"ETag", "\"\""}} << false << QString() << QString();
        QTest::newRow("ETag only") << 201 << Headers{{"ETag", "\"e\""}} << true << QStringLiteral("e") << QString();
        QTest::newRow("OC-ETag wins") << 201 << Headers{{"OC-ETag", "\"oc\""}, {"ETag", "\"plain\""}} << true << QStringLiteral("oc") << QString();
        QTest::newRow("OC-ETag only") << 201 << Headers{{"OC-ETag", "oc"}} << true << QStringLiteral("oc") << QString();
        QTest::newRow("weak etag") << 201 << Headers{{"ETag", "W/\"w\""}} << true << QStringLiteral("w") << QString();
        QTest::newRow("OC-FileId") << 201 << Headers{{"ETag", "\"e\""}, {"OC-FileId", "00001234ocid"}} << true << QStringLiteral("e")
                                   << QStringLiteral("00001234ocid");
        QTest::newRow("OC-FileID spelling") << 200 << Headers{{"ETag", "\"e\""}, {"OC-FileID", "x"}} << true << QStringLiteral("e") << QStringLiteral("x");
        QTest::newRow("204") << 204 << Headers{{"ETag", "\"e\""}} << true << QStringLiteral("e") << QString();
    }

    void testUploadReplyHeaders()
    {
        using Headers = QList<std::pair<QByteArray, QByteArray>>;
        QFETCH(int, status);
        QFETCH(Headers, headers);
        QFETCH(bool, success);
        QFETCH(QString, etag);
        QFETCH(QString, fileId);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new ScriptedReply(op, request, fakeAm(account), status, {}, headers);
        });
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource("data");
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(outcome.httpStatus, status);
        if (success) {
            QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        } else {
            QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
        }
        QCOMPARE(outcome.etag, etag);
        QCOMPARE(outcome.fileId, fileId);
    }

    void testUploadRedirectIsNoSuccess()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new ScriptedReply(
                op, request, fakeAm(account), 302, {}, {{"Location", "https://login.example.com/"}, {"ETag", "\"e\""}, {"Content-Length", "0"}});
        });
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource("data");
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QVERIFY2(outcome.error.message.contains(QLatin1String("302")), qPrintable(outcome.error.message));
        QCOMPARE(outcome.httpStatus, 302);
        QCOMPARE(outcome.etag, QString());
        QVERIFY(outcome.fdClosedAtCompletion);
    }

    void testUploadUnusableDescriptors()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        int requests = 0;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation, const QNetworkRequest &, QIODevice *) -> QNetworkReply * {
            ++requests;
            return nullptr;
        });
        TransferManager manager;
        const auto check = [&](int fd, const char *what) {
            UploadOutcome outcome;
            manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
            // synchronously
            QVERIFY2(outcome.calls == 1, what);
            QVERIFY2(outcome.error.code == ErrorCode::CannotSynchronize, what);
            QVERIFY2(outcome.fdClosedAtCompletion, what);
            QVERIFY2(outcome.httpStatus == 0, what);
        };

        check(-1, "invalid");

        const auto [writeFd, path] = newDestination();
        check(writeFd, "write-only");

        const int dirFd = ::open(QFile::encodeName(_dir.path()).constData(), O_RDONLY);
        QVERIFY(dirFd >= 0);
        check(dirFd, "directory");

        int pipeFds[2];
        QCOMPARE(::pipe(pipeFds), 0);
        check(pipeFds[0], "pipe");
        ::close(pipeFds[1]);

        QTest::qWait(50);
        QCOMPARE(requests, 0);
        QCOMPARE(manager.runningCount() + manager.queuedCount(), 0);
    }

    void testUploadCancel()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        int requests = 0;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            ++requests;
            return new FakeHangingReply(op, request, fakeAm(account));
        });
        UploadOutcome running;
        UploadOutcome queued;
        TransferManager manager;
        manager.setMaxConcurrent(1);
        const auto [fd1, path1] = newSource("one");
        const auto [fd2, path2] = newSource("two");
        manager.upload(account, account->davUrl(), QStringLiteral("a"), fd1, 1, std::nullopt, QStringLiteral("running"), uploadRecorder(running, fd1));
        manager.upload(account, account->davUrl(), QStringLiteral("b"), fd2, 1, std::nullopt, QStringLiteral("queued"), uploadRecorder(queued, fd2));
        QTRY_COMPARE(requests, 1);
        QCOMPARE(manager.runningCount(), 1);
        QCOMPARE(manager.queuedCount(), 1);

        manager.cancel(QStringLiteral("queued"));
        QCOMPARE(queued.calls, 1);
        QCOMPARE(queued.error.code, ErrorCode::Cancelled);
        QCOMPARE(queued.httpStatus, 0);
        QVERIFY(queued.fdClosedAtCompletion);

        manager.cancel(QStringLiteral("running"));
        QCOMPARE(running.calls, 1);
        QCOMPARE(running.error.code, ErrorCode::Cancelled);
        QVERIFY(running.fdClosedAtCompletion);
        QCOMPARE(manager.runningCount(), 0);

        manager.cancel(QStringLiteral("running"));
        manager.cancel(QStringLiteral("unknown"));
        QTest::qWait(50);
        QCOMPARE(running.calls, 1);
        QCOMPARE(queued.calls, 1);
        QCOMPARE(requests, 1);
    }

    void testUploadEndsWhileHashing_data()
    {
        QTest::addColumn<QString>("how");
        QTest::newRow("cancel") << QStringLiteral("cancel");
        QTest::newRow("abortAll") << QStringLiteral("abortAll");
        QTest::newRow("destroy") << QStringLiteral("destroy");
    }

    // the checksum is still being computed: nothing is sent, and the thread's duplicate descriptor goes too
    void testUploadEndsWhileHashing()
    {
        QFETCH(QString, how);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QVERIFY(setChecksumType(account, CheckSums::Algorithm::SHA256));
        int requests = 0;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation, const QNetworkRequest &, QIODevice *) -> QNetworkReply * {
            ++requests;
            return nullptr;
        });
        const QByteArray content = pseudoRandom(8 * 1024 * 1024);
        const int baseline = openDescriptors();
        UploadOutcome outcome;
        auto manager = std::make_unique<TransferManager>();
        const auto [fd, path] = newSource(content);
        manager->upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QCOMPARE(manager->runningCount(), 1);
        if (how == QLatin1String("cancel")) {
            manager->cancel(QStringLiteral("t"));
        } else if (how == QLatin1String("abortAll")) {
            manager->abortAll({ErrorCode::ServerUnreachable, QStringLiteral("stopped"), {}});
        } else {
            manager.reset();
        }
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, how == QLatin1String("abortAll") ? ErrorCode::ServerUnreachable : ErrorCode::Cancelled);
        QVERIFY(outcome.fdClosedAtCompletion);
        QTRY_COMPARE(openDescriptors(), baseline);
        QTest::qWait(100);
        QCOMPARE(requests, 0);
        QCOMPARE(outcome.calls, 1);
    }

    void testUploadTimeout()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(account));
        });
        UploadOutcome outcome;
        TransferManager manager;
        manager.setTimeout(1s);
        const auto [fd, path] = newSource("data");
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTest::qWait(300);
        QCOMPARE(outcome.calls, 0);
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 5000);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QVERIFY(outcome.fdClosedAtCompletion);
    }

    void testUploadTimeoutGrowsWithSize_data()
    {
        QTest::addColumn<qint64>("size");
        QTest::addColumn<qint64>("expectedMs");
        // 3 minutes per GB, at least the manager's timeout (7 s here), at most 30 minutes
        QTest::newRow("small") << qint64(10) << qint64(7000);
        QTest::newRow("100 MB") << qint64(100'000'000) << qint64(18'000);
        QTest::newRow("2 GB") << qint64(2'000'000'000) << qint64(360'000);
        QTest::newRow("20 GB") << qint64(20'000'000'000) << qint64(1'800'000);
    }

    void testUploadTimeoutGrowsWithSize()
    {
        QFETCH(qint64, size);
        QFETCH(qint64, expectedMs);
        // the dummy checksum reads nothing, so the sparse file is never read
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QList<QNetworkRequest> requests;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            requests.append(request);
            return new FakeHangingReply(op, request, fakeAm(account));
        });
        UploadOutcome outcome;
        TransferManager manager;
        manager.setTimeout(7s);
        const auto [fd, path] = newSparseSource(size);
        QVERIFY(fd >= 0);
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(requests.size(), 1);
        QCOMPARE(qint64(requests.first().transferTimeout()), expectedMs);
        manager.cancel(QStringLiteral("t"));
        QCOMPARE(outcome.calls, 1);
        QVERIFY(outcome.fdClosedAtCompletion);
    }

    // downloads and uploads share the cap and one FIFO queue; hashing holds a slot
    void testUploadsAndDownloadsShareTheCap()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QVERIFY(setChecksumType(account, CheckSums::Algorithm::SHA1));
        QList<QPointer<GatedReply>> replies;
        QStringList started;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            auto reply = new GatedReply(op, request, fakeAm(account));
            replies.append(reply);
            started.append((isPut(op, request) ? QStringLiteral("PUT ") : QStringLiteral("GET ")) + request.url().path().section(QLatin1Char('/'), -1));
            return reply;
        });

        std::array<UploadOutcome, 3> uploads;
        std::array<Outcome, 3> downloads;
        TransferManager manager;
        manager.setMaxConcurrent(2);
        // u0 d0 u1 d1 u2 d2
        for (int i = 0; i < 3; ++i) {
            const int up = newSource("up" + QByteArray::number(i)).first;
            manager.upload(account, account->davUrl(), QStringLiteral("u%1").arg(i), up, 1, std::nullopt, QStringLiteral("u%1").arg(i),
                uploadRecorder(uploads[i], up));
            const int down = newDestination().first;
            manager.download(account, account->davUrl(), QStringLiteral("d%1").arg(i), down, {}, QStringLiteral("d%1").arg(i), recorder(downloads[i], down));
        }
        // u0 is still hashing: it holds its slot
        QCOMPARE(manager.runningCount(), 2);
        QCOMPARE(manager.queuedCount(), 4);
        QTRY_COMPARE(started.size(), 2);
        QCOMPARE(started, (QStringList{QStringLiteral("GET d0"), QStringLiteral("PUT u0")}));

        // u0 ends: u1 starts (hashing first), then d1 when d0 ends
        replies[1]->release();
        QTRY_COMPARE(uploads[0].calls, 1);
        QVERIFY2(!uploads[0].error, qPrintable(uploads[0].error.message));
        QCOMPARE(uploads[0].etag, QStringLiteral("gated"));
        QTRY_COMPARE(started.size(), 3);
        QCOMPARE(started.last(), QStringLiteral("PUT u1"));

        manager.cancel(QStringLiteral("d0"));
        QCOMPARE(downloads[0].error.code, ErrorCode::Cancelled);
        QTRY_COMPARE(started.size(), 4);
        QCOMPARE(started.last(), QStringLiteral("GET d1"));
        QCOMPARE(manager.runningCount(), 2);
        QCOMPARE(manager.queuedCount(), 2);

        // abortAll ends every one exactly once
        manager.abortAll({ErrorCode::ServerUnreachable, QStringLiteral("stopped"), {}});
        for (int i = 0; i < 3; ++i) {
            QCOMPARE(uploads[i].calls, 1);
            QVERIFY(uploads[i].fdClosedAtCompletion);
            QCOMPARE(downloads[i].calls, 1);
            QVERIFY(downloads[i].fdClosedAtCompletion);
        }
        QCOMPARE(uploads[2].error.message, QStringLiteral("stopped"));
        QCOMPARE(downloads[2].error.message, QStringLiteral("stopped"));
        QTest::qWait(50);
        QCOMPARE(started.size(), 4);
        QCOMPARE(manager.runningCount() + manager.queuedCount(), 0);
    }

    // a PUT parked in the JobQueue for a credential refresh and ended must never be resent, not
    // even with whatever file now has its descriptor number
    void testUploadEndWhileParkedForCredentials_data()
    {
        QTest::addColumn<bool>("useAbortAll");
        QTest::newRow("cancel") << false;
        QTest::newRow("abortAll") << true;
    }

    void testUploadEndWhileParkedForCredentials()
    {
        QFETCH(bool, useAbortAll);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        JobQueueGuard guard(account->jobQueue());
        QList<SeenPut> puts;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) -> QNetworkReply * {
            puts.append(seePut(request, body));
            if (puts.size() == 1) {
                guard.block();
                return new FakeErrorReply(op, request, fakeAm(account), 401);
            }
            return nullptr;
        });

        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource("mine");
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QCOMPARE(outcome.calls, 0);

        if (useAbortAll) {
            manager.abortAll({ErrorCode::ServerUnreachable, QStringLiteral("stopped"), {}});
        } else {
            manager.cancel(QStringLiteral("t"));
        }
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, useAbortAll ? ErrorCode::ServerUnreachable : ErrorCode::Cancelled);
        QVERIFY(outcome.fdClosedAtCompletion);

        // the old descriptor number now belongs to another file
        const auto [victim, victimPath] = newSource("not yours");
        QVERIFY(victim >= 0);

        guard.unblock();
        QTest::qWait(200);
        ::close(victim);
        QCOMPARE(puts.size(), 1);
        QCOMPARE(outcome.calls, 1);
        QVERIFY(!fakeAm(account)->currentRemoteState().find(QStringLiteral("f")));
    }

    void testParkedUploadAndCredentialsRejected_data()
    {
        QTest::addColumn<bool>("signedOut");
        QTest::addColumn<ErrorCode>("expected");
        QTest::newRow("transient refresh failure") << false << ErrorCode::ServerUnreachable;
        QTest::newRow("signed out") << true << ErrorCode::NotAuthenticated;
    }

    void testParkedUploadAndCredentialsRejected()
    {
        QFETCH(bool, signedOut);
        QFETCH(ErrorCode, expected);
        FileInfo root;
        root.mkdir(QStringLiteral("d"));
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        auto credentials = account->credentials();
        bool reject = true;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (reject && request.url().path().endsWith(QLatin1String("/d/first"))) {
                Q_EMIT credentials->authenticationStarted();
                return new FakeErrorReply(op, request, fakeAm(account), 401);
            }
            return nullptr;
        });

        UploadOutcome outcome;
        UploadOutcome next;
        TransferManager manager;
        manager.setMaxConcurrent(1);
        const auto [fd, path] = newSource("first");
        const auto [fd2, path2] = newSource("second");
        manager.upload(account, account->davUrl(), QStringLiteral("d/first"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        manager.upload(account, account->davUrl(), QStringLiteral("d/second"), fd2, 1, std::nullopt, QStringLiteral("next"), uploadRecorder(next, fd2));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QCOMPARE(manager.queuedCount(), 1);

        reject = false;
        if (signedOut) {
            static_cast<FakeCredentials *>(credentials)->setReady(false);
        }
        Q_EMIT credentials->authenticationFailed();
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, expected);
        QVERIFY(outcome.fdClosedAtCompletion);
        if (signedOut) {
            static_cast<FakeCredentials *>(credentials)->setReady(true);
        }
        // the slot is free again
        QTRY_COMPARE(next.calls, 1);
        QVERIFY2(!next.error, qPrintable(next.error.message));
        QCOMPARE(fakeAm(account)->currentRemoteState().find(QStringLiteral("d/second"))->contentSize, 6);
        QTest::qWait(50);
        QCOMPARE(outcome.calls, 1);
        QVERIFY(!fakeAm(account)->currentRemoteState().find(QStringLiteral("d/first")));
    }

    // a parked PUT that the refresh releases is resent whole
    void testUploadRetriedAfterRefresh()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        JobQueueGuard guard(account->jobQueue());
        QList<SeenPut> puts;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) -> QNetworkReply * {
            puts.append(seePut(request, body));
            if (puts.size() == 1) {
                guard.block();
                // as a server that read the body before refusing it
                if (body) {
                    body->readAll();
                }
                return new FakeErrorReply(op, request, fakeAm(account), 401);
            }
            return nullptr;
        });
        const QByteArray content(5000, 'r');
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource(content);
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        guard.unblock();
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(puts.size(), 2);
        QCOMPARE(puts.last().body, content);
        QCOMPARE(fakeAm(account)->currentRemoteState().find(QStringLiteral("f"))->contentSize, 5000);
    }

    void testUploadWatchdogWhileParked()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        JobQueueGuard guard(account->jobQueue());
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            guard.block();
            return new FakeErrorReply(op, request, fakeAm(account), 401);
        });
        UploadOutcome outcome;
        TransferManager manager;
        manager.setTimeout(1s);
        const auto [fd, path] = newSource("data");
        QElapsedTimer timer;
        timer.start();
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 5000);
        QVERIFY(timer.elapsed() >= 1900);
        // the refresh never ended: still waiting for credentials
        QCOMPARE(outcome.error.code, ErrorCode::NotAuthenticated);
        QVERIFY(outcome.fdClosedAtCompletion);
    }

    // queued for credentials before it was ever sent, then dropped by JobQueue::clear(): the job
    // deletes itself without finishing; its device (the descriptor) is closed before the completion
    void testUploadDroppedBeforeSent()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        JobQueueGuard guard(account->jobQueue());
        int requests = 0;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation, const QNetworkRequest &, QIODevice *) -> QNetworkReply * {
            ++requests;
            return nullptr;
        });
        guard.block();
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource("data");
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QCOMPARE(outcome.calls, 0);
        guard.clear();
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(manager.runningCount(), 0);
        QTest::qWait(50);
        QCOMPARE(requests, 0);
        QCOMPARE(outcome.calls, 1);
    }

    // review round 1 (W3-E), 1: a failed refresh while a request waits unsent in the blocked
    // JobQueue (it has no reply yet) must not ask the job for its reply; the JobQueue drops it
    void testAuthFailedWhileQueuedUnsent_data()
    {
        QTest::addColumn<bool>("upload");
        QTest::addColumn<bool>("signedOut");
        QTest::addColumn<ErrorCode>("expected");
        QTest::newRow("download, transient") << false << false << ErrorCode::ServerUnreachable;
        QTest::newRow("download, signed out") << false << true << ErrorCode::NotAuthenticated;
        QTest::newRow("upload, transient") << true << false << ErrorCode::ServerUnreachable;
        QTest::newRow("upload, signed out") << true << true << ErrorCode::NotAuthenticated;
    }

    void testAuthFailedWhileQueuedUnsent()
    {
        QFETCH(bool, upload);
        QFETCH(bool, signedOut);
        QFETCH(ErrorCode, expected);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        auto credentials = account->credentials();
        int requests = 0;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation, const QNetworkRequest &, QIODevice *) -> QNetworkReply * {
            ++requests;
            return nullptr;
        });
        // a refresh is in progress: the account's own guard blocks the JobQueue
        Q_EMIT credentials->authenticationStarted();

        Outcome downloaded;
        UploadOutcome uploaded;
        Outcome next;
        TransferManager manager;
        manager.setMaxConcurrent(1);
        int fd = -1;
        if (upload) {
            fd = newSource("data").first;
            manager.upload(account, account->davUrl(), QStringLiteral("A/up"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(uploaded, fd));
        } else {
            fd = newDestination().first;
            manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, {}, QStringLiteral("t"), recorder(downloaded, fd));
        }
        const auto [nextFd, nextPath] = newDestination();
        manager.download(account, account->davUrl(), QStringLiteral("B/b1"), nextFd, {}, QStringLiteral("next"), recorder(next, nextFd));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QCOMPARE(manager.runningCount(), 1);
        QCOMPARE(manager.queuedCount(), 1);
        QCOMPARE(requests, 0);

        if (signedOut) {
            static_cast<FakeCredentials *>(credentials)->setReady(false);
        }
        // Account clears the JobQueue: the unsent job is aborted and deletes itself
        Q_EMIT credentials->authenticationFailed();
        const int calls = upload ? uploaded.calls : downloaded.calls;
        QCOMPARE(calls, 0);
        QTRY_COMPARE(upload ? uploaded.calls : downloaded.calls, 1);
        QCOMPARE(upload ? uploaded.error.code : downloaded.error.code, expected);
        QVERIFY(upload ? uploaded.fdClosedAtCompletion : downloaded.fdClosedAtCompletion);
        if (signedOut) {
            static_cast<FakeCredentials *>(credentials)->setReady(true);
        }

        // the slot is free again
        QTRY_COMPARE(next.calls, 1);
        QVERIFY2(!next.error, qPrintable(next.error.message));
        QCOMPARE(contents(nextPath).size(), 16);
        QCOMPARE(requests, 1);
        QTest::qWait(50);
        QCOMPARE(upload ? uploaded.calls : downloaded.calls, 1);
    }

    void testUploadCompletionDestroysManager()
    {
        FileInfo root;
        root.mkdir(QStringLiteral("d"));
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (!request.url().path().endsWith(QLatin1String("/d/first"))) {
                return new FakeHangingReply(op, request, fakeAm(account));
            }
            return nullptr;
        });
        QPointer<TransferManager> manager = new TransferManager;
        manager->setMaxConcurrent(2);
        int calls = 0;
        const auto [fd, path] = newSource("first");
        manager->upload(account, account->davUrl(), QStringLiteral("d/first"), fd, 1, std::nullopt, QStringLiteral("first"),
            [&](const Error &error, const QString &, const QString &, int) {
                ++calls;
                QVERIFY(!error);
                delete manager.data();
            });
        std::array<UploadOutcome, 3> others;
        for (int i = 0; i < 3; ++i) {
            const int other = newSource("other").first;
            manager->upload(account, account->davUrl(), QStringLiteral("d/o%1").arg(i), other, 1, std::nullopt, QStringLiteral("o%1").arg(i),
                uploadRecorder(others[i], other));
        }
        QTRY_VERIFY(!manager);
        QCOMPARE(calls, 1);
        for (const auto &other : others) {
            QCOMPARE(other.calls, 1);
            QCOMPARE(other.error.code, ErrorCode::Cancelled);
            QVERIFY(other.fdClosedAtCompletion);
        }
        QTest::qWait(50);
        QCOMPARE(calls, 1);
    }

    void testUploadCompletionMayReenter()
    {
        FileInfo root;
        root.insert(QStringLiteral("remote"), 16_B, 'g');
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        Outcome downloaded;
        UploadOutcome second;
        TransferManager manager;
        const auto [fd1, path1] = newSource("first");
        const auto [fd2, path2] = newDestination();
        const auto [fd3, path3] = newSource("third");
        manager.upload(account, account->davUrl(), QStringLiteral("up"), fd1, 1, std::nullopt, QStringLiteral("1"),
            [&, fd2 = fd2, fd3 = fd3](const Error &error, const QString &, const QString &, int) {
                QVERIFY(!error);
                manager.download(account, account->davUrl(), QStringLiteral("remote"), fd2, {}, QStringLiteral("2"), recorder(downloaded, fd2));
                manager.upload(account, account->davUrl(), QStringLiteral("up2"), fd3, 1, std::nullopt, QStringLiteral("3"), uploadRecorder(second, fd3));
            });
        QTRY_COMPARE(downloaded.calls, 1);
        QTRY_COMPARE(second.calls, 1);
        QVERIFY2(!downloaded.error, qPrintable(downloaded.error.message));
        QVERIFY2(!second.error, qPrintable(second.error.message));
        QCOMPARE(contents(path2), QByteArray(16, 'g'));
        QCOMPARE(fakeAm(account)->currentRemoteState().find(QStringLiteral("up2"))->contentSize, 5);
    }

    void testUploadDestructionCompletesPending()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(account));
        });
        UploadOutcome running;
        UploadOutcome queued;
        auto manager = std::make_unique<TransferManager>();
        manager->setMaxConcurrent(1);
        const auto [fd1, path1] = newSource("one");
        const auto [fd2, path2] = newSource("two");
        manager->upload(account, account->davUrl(), QStringLiteral("a"), fd1, 1, std::nullopt, QStringLiteral("1"), uploadRecorder(running, fd1));
        manager->upload(account, account->davUrl(), QStringLiteral("b"), fd2, 1, std::nullopt, QStringLiteral("2"), uploadRecorder(queued, fd2));
        QTest::qWait(20);
        manager.reset();
        QCOMPARE(running.calls, 1);
        QCOMPARE(running.error.code, ErrorCode::Cancelled);
        QVERIFY(running.fdClosedAtCompletion);
        QCOMPARE(queued.calls, 1);
        QCOMPARE(queued.error.code, ErrorCode::Cancelled);
        QVERIFY(queued.fdClosedAtCompletion);

        // and a manager being destroyed takes no new upload
        UploadOutcome late;
        QPointer<TransferManager> dying = new TransferManager;
        dying->upload(account, account->davUrl(), QStringLiteral("x"), newSource("x").first, 1, std::nullopt, QStringLiteral("x"),
            [&](const Error &, const QString &, const QString &, int) {
                if (dying) {
                    const auto [fd, path] = newSource("late");
                    dying->upload(account, account->davUrl(), QStringLiteral("late"), fd, 1, std::nullopt, QStringLiteral("late"), uploadRecorder(late, fd));
                }
            });
        delete dying.data();
        QCOMPARE(late.calls, 1);
        QCOMPARE(late.error.code, ErrorCode::Cancelled);
        QVERIFY(late.fdClosedAtCompletion);
        QTest::qWait(20);
    }

    void testLargeUploadToTheFakeServer()
    {
        FileInfo root;
        root.mkdir(QStringLiteral("dir"));
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        QVERIFY(setChecksumType(account, CheckSums::Algorithm::SHA1));
        QList<SeenPut> puts;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) -> QNetworkReply * {
            if (isPut(op, request)) {
                puts.append(seePut(request, body));
            }
            return nullptr;
        });
        const QByteArray content = pseudoRandom(5 * 1024 * 1024 + 123);
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource(content);
        manager.upload(account, account->davUrl(), QStringLiteral("dir/big"), fd, 1600000000, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 60000);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(fakeAm(account)->currentRemoteState().find(QStringLiteral("dir/big"))->contentSize, content.size());
        QCOMPARE(puts.size(), 1);
        QVERIFY(puts.first().body == content);
        QCOMPARE(puts.first().request.rawHeader("OC-Checksum"), "SHA1:" + checksumOf(content, CheckSums::Algorithm::SHA1));
    }

    // W3-E review: a parked PUT that the credential refresh releases is resent from the same
    // descriptor. If the file grew in between, the body is longer than what was hashed.
    // Invariant that must hold on the wire: the OC-Checksum header describes the bytes sent, or
    // the transfer fails. Today the stale header is sent with the longer body, and only the
    // server's own check (400) would catch it: see the QEXPECT_FAIL.
    void testFileChangedBeforeFirstSend_data()
    {
        QTest::addColumn<QString>("change");
        QTest::newRow("appended") << QStringLiteral("appended");
        QTest::newRow("truncated") << QStringLiteral("truncated");
        QTest::newRow("rewritten, same size, new mtime") << QStringLiteral("mtime");
    }

    // the size and mtime are taken when the checksum is computed; a change before the PUT goes out fails it, unsent
    void testFileChangedBeforeFirstSend()
    {
        QFETCH(QString, change);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QVERIFY(setChecksumType(account, CheckSums::Algorithm::SHA1));
        int requests = 0;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation, const QNetworkRequest &, QIODevice *) -> QNetworkReply * {
            ++requests;
            return nullptr;
        });
        const QByteArray content = pseudoRandom(100000);
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource(content);
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        // started at once: the state is taken, the checksum is being computed
        QCOMPARE(manager.runningCount(), 1);
        const int writer = ::open(QFile::encodeName(path).constData(), O_WRONLY);
        QVERIFY(writer >= 0);
        if (change == QLatin1String("appended")) {
            QCOMPARE(::pwrite(writer, "x", 1, content.size()), ssize_t(1));
        } else if (change == QLatin1String("truncated")) {
            QCOMPARE(::ftruncate(writer, 10), 0);
        } else {
            QCOMPARE(::pwrite(writer, "x", 1, 0), ssize_t(1));
            // a different mtime for sure, whatever the clock's resolution
            const struct timespec times[2] = {{0, UTIME_OMIT}, {1600000000, 0}};
            QCOMPARE(::futimens(writer, times), 0);
        }
        ::close(writer);
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
        QVERIFY(outcome.fdClosedAtCompletion);
        QTest::qWait(50);
        QCOMPARE(requests, 0);
        QCOMPARE(outcome.calls, 1);
    }

    // a file that changes while its upload waits for a slot is sent as it is when the upload starts
    void testFileChangedWhileQueuedIsSentAsItIsAtStart()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QVERIFY(setChecksumType(account, CheckSums::Algorithm::SHA1));
        QList<QPointer<GatedReply>> gated;
        QList<SeenPut> puts;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) -> QNetworkReply * {
            if (request.url().path().endsWith(QLatin1String("/blocker"))) {
                auto reply = new GatedReply(op, request, fakeAm(account));
                gated.append(reply);
                return reply;
            }
            puts.append(seePut(request, body));
            return new ScriptedReply(op, request, fakeAm(account), 201, {}, {{"ETag", "\"e\""}});
        });
        UploadOutcome blocker;
        UploadOutcome outcome;
        TransferManager manager;
        manager.setMaxConcurrent(1);
        const auto [blockerFd, blockerPath] = newSource("b");
        manager.upload(account, account->davUrl(), QStringLiteral("blocker"), blockerFd, 1, std::nullopt, QStringLiteral("b"), uploadRecorder(blocker, blockerFd));
        const auto [fd, path] = newSource("old");
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(gated.size(), 1);
        QCOMPARE(manager.queuedCount(), 1);

        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Append));
        QVERIFY(file.write(" and new") == 8);
        file.close();

        gated.first()->release();
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(puts.size(), 1);
        QCOMPARE(puts.first().body, QByteArrayLiteral("old and new"));
        QCOMPARE(puts.first().request.rawHeader("OC-Checksum"), "SHA1:" + checksumOf("old and new", CheckSums::Algorithm::SHA1));
        QCOMPARE(puts.first().request.rawHeader("Content-Length"), QByteArrayLiteral("11"));
        QCOMPARE(puts.first().request.rawHeader("OC-Total-Length"), QByteArrayLiteral("11"));
    }

    void testFileAppendedWhileParkedIsNotSentWithStaleChecksum()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QVERIFY(setChecksumType(account, CheckSums::Algorithm::SHA1));
        JobQueueGuard guard(account->jobQueue());
        QList<SeenPut> puts;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body) -> QNetworkReply * {
            puts.append(seePut(request, body));
            if (puts.size() == 1) {
                guard.block();
                if (body) {
                    body->readAll();
                }
                return new FakeErrorReply(op, request, fakeAm(account), 401);
            }
            // a server that accepts anything: what the client reports is what we see
            return new ScriptedReply(op, request, fakeAm(account), 201, {}, {{"ETag", "\"e\""}});
        });

        const QByteArray content = pseudoRandom(50000);
        UploadOutcome outcome;
        TransferManager manager;
        const auto [fd, path] = newSource(content);
        manager.upload(account, account->davUrl(), QStringLiteral("f"), fd, 1, std::nullopt, QStringLiteral("t"), uploadRecorder(outcome, fd));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QCOMPARE(puts.size(), 1);
        // first attempt: header and body agree
        QCOMPARE(puts.first().request.rawHeader("OC-Checksum"), "SHA1:" + checksumOf(content, CheckSums::Algorithm::SHA1));
        QCOMPARE(puts.first().body, content);

        // the writer appends while the request is parked
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Append));
        QVERIFY(file.write("appended") == 8);
        file.close();

        guard.unblock();
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY(outcome.fdClosedAtCompletion);
        // the resend notices the change before a byte goes out and fails, retryable; the system
        // issues the write again with the new content
        QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
        QCOMPARE(outcome.etag, QString());
        // the fake sees the request when it is created; it is aborted right after, unanswered
        QCOMPARE(puts.size(), 2);
        // never more than the size the checksum covers, never the grown file's length
        QCOMPARE(puts.last().request.rawHeader("OC-Checksum"), "SHA1:" + checksumOf(content, CheckSums::Algorithm::SHA1));
        QCOMPARE(puts.last().request.rawHeader("Content-Length"), QByteArray::number(content.size()));
        QCOMPARE(puts.last().request.rawHeader("OC-Total-Length"), QByteArray::number(content.size()));
        QCOMPARE(puts.last().body, content);
        QTest::qWait(50);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(puts.size(), 2);
    }

    // Randomised interleavings of uploads and downloads with cancel(), abortAll(), a blocked
    // JobQueue with failed credential refreshes and the watchdog, under every cap from 1 to 4.
    // Invariants: every completion runs exactly once with its descriptor closed; the number of live
    // requests never exceeds the cap; when nothing is parked, exactly the first (cap) live transfers
    // in submission order run (FIFO); everything ends.
    void testRandomInterleavings_data()
    {
        QTest::addColumn<uint>("seed");
        QTest::addColumn<int>("cap");
        QTest::addColumn<bool>("withWatchdog");
        for (uint seed = 1; seed <= 8; ++seed) {
            QTest::addRow("seed %u cap %u", seed, (seed - 1) % 4 + 1) << seed << int((seed - 1) % 4 + 1) << (seed % 3 == 0);
        }
        QTest::newRow("seed 101 cap 1") << 101u << 1 << false;
        QTest::newRow("seed 202 cap 2") << 202u << 2 << false;
        QTest::newRow("seed 303 cap 3") << 303u << 3 << false;
        QTest::newRow("seed 404 cap 4") << 404u << 4 << false;
    }

    void testRandomInterleavings()
    {
        QFETCH(uint, seed);
        QFETCH(int, cap);
        QFETCH(bool, withWatchdog);

        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        QVERIFY(setChecksumType(account, CheckSums::Algorithm::SHA1));
        auto credentials = account->credentials();
        JobQueueGuard guard(account->jobQueue());
        bool blocked = false;

        constexpr int count = 28;
        // linear congruential, so that the sequence doesn't depend on the standard library
        quint32 state = seed * 2654435761u + 12345u;
        const auto random = [&state](int bound) {
            state = state * 1664525u + 1013904223u;
            return static_cast<int>((state >> 8) % static_cast<quint32>(bound));
        };

        struct Entry
        {
            bool upload = false;
            int fd = -1;
            int calls = 0;
            bool fdClosed = true;
            ErrorCode code = ErrorCode::None;
        };
        std::array<Entry, count> entries;
        QList<QPointer<GatedReply>> replies; // parallel to replyOwner
        QList<int> replyOwner;
        int overCap = 0;
        const auto idOf = [](const QUrl &url) { return url.path().section(QLatin1Char('x'), -1).toInt(); };
        const auto liveReplies = [&] {
            int n = 0;
            for (const auto &reply : replies) {
                if (reply && !reply->isFinished()) {
                    ++n;
                }
            }
            return n;
        };
        {
            // a first upload and download open the process's lazily created descriptors: measure the leak after them
            TransferManager warmUp;
            UploadOutcome up;
            Outcome down;
            const int upFd = newSource("warm").first;
            warmUp.upload(account, account->davUrl(), QStringLiteral("warm"), upFd, 1, std::nullopt, QStringLiteral("up"), uploadRecorder(up, upFd));
            QTRY_COMPARE_WITH_TIMEOUT(up.calls, 1, 10000);
            const int downFd = newDestination().first;
            warmUp.download(account, account->davUrl(), QStringLiteral("warm"), downFd, {}, QStringLiteral("down"), recorder(down, downFd));
            QTRY_COMPARE_WITH_TIMEOUT(down.calls, 1, 10000);
            QVERIFY2(!up.error && !down.error, "the warm-up transfers failed");
        }
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            auto reply = new GatedReply(op, request, fakeAm(account));
            replies.append(reply);
            replyOwner.append(idOf(request.url()));
            if (liveReplies() > cap) {
                ++overCap;
            }
            return reply;
        });

        const int openBefore = openDescriptors();
        TransferManager manager;
        manager.setMaxConcurrent(cap);
        int submitted = 0;
        QList<int> completionOrder;

        const auto submit = [&] {
            const int i = submitted++;
            auto &entry = entries[i];
            entry.upload = random(2) == 0;
            const QString id = QStringLiteral("t%1").arg(i);
            const QString rel = QStringLiteral("x%1").arg(i);
            if (entry.upload) {
                entry.fd = newSource("content " + QByteArray::number(i)).first;
            } else {
                entry.fd = newDestination().first;
            }
            entry.fdClosed = false;
            const int fd = entry.fd;
            const auto done = [&entries, &completionOrder, i, fd](ErrorCode code) {
                auto &e = entries[i];
                ++e.calls;
                e.code = code;
                e.fdClosed = isClosed(fd);
                completionOrder.append(i);
            };
            if (entry.upload) {
                manager.upload(account, account->davUrl(), rel, fd, 1, std::nullopt, id,
                    [done](const Error &error, const QString &, const QString &, int) { done(error.code); });
            } else {
                manager.download(account, account->davUrl(), rel, fd, {}, id,
                    [done](const Error &error, const QString &, qint64, qint64, const QByteArray &) { done(error.code); });
            }
        };

        const auto live = [&] {
            QList<int> result;
            for (int i = 0; i < submitted; ++i) {
                if (entries[i].calls == 0) {
                    result.append(i);
                }
            }
            return result;
        };
        // FIFO and cap: once nothing is parked, the first `cap` live transfers run and the rest wait
        const auto checkStructure = [&](bool strict) {
            const int liveCount = live().size();
            QVERIFY2(manager.runningCount() <= cap, "more transfers running than the cap");
            QCOMPARE(manager.runningCount() + manager.queuedCount(), liveCount);
            QVERIFY2(overCap == 0, "more live requests than the cap");
            if (!strict) {
                return;
            }
            const QList<int> expected = live().mid(0, cap);
            const auto seen = [&] {
                QList<int> result;
                for (int r = 0; r < replies.size(); ++r) {
                    if (replies[r] && !replies[r]->isFinished() && entries[replyOwner[r]].calls == 0) {
                        result.append(replyOwner[r]);
                    }
                }
                std::sort(result.begin(), result.end());
                return result;
            };
            QTRY_VERIFY2_WITH_TIMEOUT(manager.runningCount() == expected.size() && seen() == expected,
                qPrintable(QStringLiteral("running %1 (want %2), requests %3, want %4")
                               .arg(manager.runningCount()).arg(expected.size()).arg(QDebug::toString(seen()), QDebug::toString(expected))),
                5000);
        };

        for (int step = 0; step < 160; ++step) {
            if (withWatchdog && step == 70) {
                // transfers started from now on end by themselves when left idle
                manager.setTimeout(1s);
            }
            const int roll = random(20);
            if (roll < 6) {
                if (submitted < count) {
                    submit();
                }
            } else if (roll < 11) {
                // finish a live request
                QList<GatedReply *> open;
                for (const auto &reply : replies) {
                    if (reply && !reply->isFinished()) {
                        open.append(reply);
                    }
                }
                if (!open.isEmpty()) {
                    open.at(random(open.size()))->release();
                }
            } else if (roll < 14) {
                // cancel any id: queued, running, finished, or one that never existed
                manager.cancel(QStringLiteral("t%1").arg(random(count + 2)));
            } else if (roll == 14) {
                if (random(4) == 0) {
                    manager.abortAll({ErrorCode::ServerUnreachable, QStringLiteral("stopped"), {}});
                }
            } else if (roll == 15) {
                if (!blocked) {
                    blocked = guard.block();
                }
            } else if (roll == 16) {
                if (blocked) {
                    guard.unblock();
                    blocked = false;
                }
            } else if (roll == 17) {
                // a failed refresh attempt: Account clears the JobQueue, parked transfers end
                if (random(2) == 0) {
                    static_cast<FakeCredentials *>(credentials)->setReady(false);
                }
                Q_EMIT credentials->authenticationFailed();
                static_cast<FakeCredentials *>(credentials)->setReady(true);
            }
            QTest::qWait(1);
            // parked jobs hold slots but have no reply: only the counts are checked then
            const bool parked = blocked || account->jobQueue()->size() > 0;
            checkStructure(!parked);
            if (QTest::currentTestFailed()) {
                return;
            }
        }

        // drain: unblock, let idle watchdogs fire (those transfers that have one), then finish the rest
        if (blocked) {
            guard.unblock();
        }
        while (submitted < count) {
            submit();
        }
        if (withWatchdog) {
            QTest::qWait(2500);
        }
        for (int round = 0; round < 400 && (manager.runningCount() || manager.queuedCount()); ++round) {
            for (const auto &reply : replies) {
                if (reply && !reply->isFinished()) {
                    reply->release();
                }
            }
            QTest::qWait(5);
            QVERIFY(liveReplies() <= cap);
        }
        QCOMPARE(manager.runningCount() + manager.queuedCount(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(account->jobQueue()->size(), size_t(0), 5000);

        int succeeded = 0;
        int cancelled = 0;
        for (int i = 0; i < count; ++i) {
            QVERIFY2(entries[i].calls == 1, qPrintable(QStringLiteral("transfer %1 completed %2 times").arg(i).arg(entries[i].calls)));
            QVERIFY2(entries[i].fdClosed, qPrintable(QStringLiteral("transfer %1: descriptor still open at completion").arg(i)));
            succeeded += entries[i].code == ErrorCode::None;
            cancelled += entries[i].code == ErrorCode::Cancelled;
        }
        QCOMPARE(completionOrder.size(), count);
        QCOMPARE(overCap, 0);
        // a descriptor leak would show here (the thread pool's duplicates are closed by their threads)
        QTRY_COMPARE_WITH_TIMEOUT(openDescriptors(), openBefore, 5000);
        // the run did exercise both outcomes
        QVERIFY2(succeeded > 0, "no transfer succeeded: the run proves little");
        QVERIFY2(succeeded + cancelled < count || cancelled > 0, "no transfer was cancelled or failed");
    }

    // TUS uploads (W5-B)

    void testTusUploadCreatesFile()
    {
        FileInfo root;
        root.mkdir(QStringLiteral("dir"));
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        QList<std::tuple<QString, qint64, qint64>> progress;
        connect(&manager, &TransferManager::progress, this, [&](const QString &id, qint64 done, qint64 total) { progress.append({id, done, total}); });

        const QByteArray content = pseudoRandom(350);
        const auto [unused, path] = newSource(content);
        ::close(unused);
        const int baseline = openDescriptors();
        const auto outcome = uploadFile(manager, account, QStringLiteral("dir/big.bin"), path, 1700000000, std::nullopt, /*ifNoneMatchAny=*/true);
        QCOMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QVERIFY(outcome.fdClosedAtCompletion);
        // as oCIS: no etag on completion; the owner lists the item
        QVERIFY(outcome.etag.isEmpty());
        const auto *info = fakeAm(account)->currentRemoteState().find(QStringLiteral("dir/big.bin"));
        QVERIFY(info);
        QCOMPARE(outcome.fileId, QString::fromUtf8(info->fileId));
        QCOMPARE(outcome.httpStatus, 204);
        // what to compare with the listing's checksum, as the etag is empty
        QCOMPARE(outcome.checksum, "SHA1:" + checksumOf(content, CheckSums::Algorithm::SHA1));

        QCOMPARE(server.dataOf(QStringLiteral("dir/big.bin")), content);
        QCOMPARE(info->contentSize, 350);
        QCOMPARE(info->lastModifiedInSecondsUTC(), 1700000000);
        const auto post = server.seen.first();
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("POST"), QStringLiteral("PATCH@100"), QStringLiteral("PATCH@200"), QStringLiteral("PATCH@300")}));
        QCOMPARE(post.bodySize, 100);
        QCOMPARE(post.request.rawHeader("If-None-Match"), QByteArrayLiteral("*"));
        QCOMPARE(post.request.rawHeader("X-OC-Mtime"), QByteArrayLiteral("1700000000"));
        QCOMPARE(post.request.rawHeader("Upload-Length"), QByteArrayLiteral("350"));
        const QByteArray metadata = post.request.rawHeader("Upload-Metadata");
        QVERIFY(metadata.contains(QByteArray("filename " + QByteArrayLiteral("dir/big.bin").toBase64())));
        QVERIFY(metadata.contains(QByteArray("checksum " + QByteArray("SHA1 " + checksumOf(content, CheckSums::Algorithm::SHA1)).toBase64())));
        QVERIFY(!post.request.hasRawHeader("If-Match"));

        // done: no row left, no descriptor (the chunks' duplicates included)
        QVERIFY(!store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin")));
        QTRY_COMPARE(openDescriptors(), baseline);
        QVERIFY(!progress.isEmpty());
        QCOMPARE(std::get<2>(progress.last()), qint64(350));
        QCOMPARE(manager.runningCount(), 0);
    }

    void testTusOrPut_data()
    {
        QTest::addColumn<qint64>("size");
        QTest::addColumn<quint64>("maxChunkSize");
        QTest::addColumn<QString>("extensions");
        QTest::addColumn<int>("checksum");
        QTest::addColumn<qint64>("mtime");
        QTest::addColumn<QString>("ifMatch");
        QTest::addColumn<bool>("ifNoneMatchAny");
        QTest::addColumn<bool>("expectTus");
        QTest::addColumn<QString>("resumable");

        const QString creation = QStringLiteral("creation,creation-with-upload");
        const int sha1 = int(CheckSums::Algorithm::SHA1);
        QTest::newRow("larger than a chunk: TUS") << qint64(101) << quint64(100) << creation << sha1 << qint64(1) << QString() << false << true << QStringLiteral("yes");
        QTest::newRow("If-None-Match: TUS") << qint64(500) << quint64(100) << creation << sha1 << qint64(1) << QString() << true << true << QStringLiteral("yes");
        QTest::newRow("one chunk: PUT") << qint64(100) << quint64(100) << creation << sha1 << qint64(1) << QString() << false << false << QStringLiteral("yes");
        QTest::newRow("If-Match: PUT") << qint64(500) << quint64(100) << creation << sha1 << qint64(1) << QStringLiteral("\"e\"") << false << false << QStringLiteral("yes");
        QTest::newRow("If-Match any: PUT") << qint64(500) << quint64(100) << creation << sha1 << qint64(1) << QStringLiteral("*") << false << false << QStringLiteral("yes");
        QTest::newRow("no creation-with-upload: PUT") << qint64(500) << quint64(100) << QStringLiteral("creation") << sha1 << qint64(1) << QString() << false
                                                      << false << QStringLiteral("yes");
        QTest::newRow("no checksum: PUT") << qint64(500) << quint64(100) << creation << int(CheckSums::Algorithm::PARSE_ERROR) << qint64(1) << QString()
                                          << false << false << QStringLiteral("yes");
        QTest::newRow("no mtime: PUT") << qint64(500) << quint64(100) << creation << sha1 << qint64(0) << QString() << false << false << QStringLiteral("yes");
        QTest::newRow("no max chunk size, small: PUT") << qint64(500) << quint64(0) << creation << sha1 << qint64(1) << QString() << false << false << QStringLiteral("yes");
        QTest::newRow("no max chunk size, large: TUS in one request")
            << TransferManager::DefaultTusChunkSize + 1 << quint64(0) << creation << sha1 << qint64(1) << QString() << false << true << QStringLiteral("yes");
        // TUS only when resumable
        QTest::newRow("no store: PUT") << qint64(500) << quint64(100) << creation << sha1 << qint64(1) << QString() << true << false
                                       << QStringLiteral("no store");
        QTest::newRow("no parent id: PUT") << qint64(500) << quint64(100) << creation << sha1 << qint64(1) << QString() << true << false
                                           << QStringLiteral("no parent");
        QTest::newRow("no TUS: PUT") << qint64(500) << quint64(100) << QString() << sha1 << qint64(1) << QString() << false << false << QStringLiteral("yes");
    }

    void testTusOrPut()
    {
        QFETCH(qint64, size);
        QFETCH(quint64, maxChunkSize);
        QFETCH(QString, extensions);
        QFETCH(int, checksum);
        QFETCH(qint64, mtime);
        QFETCH(QString, ifMatch);
        QFETCH(bool, ifNoneMatchAny);
        QFETCH(bool, expectTus);
        QFETCH(QString, resumable);

        FileInfo root;
        root.insert(QStringLiteral("f"), 1_B, 'x');
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        if (extensions.isNull()) {
            account->setCapabilities({account->url(), TestUtils::testCapabilities(CheckSums::Algorithm::SHA1)});
            QVERIFY(!account->capabilities().tusSupport().isValid());
        } else {
            setTusCapabilities(account, maxChunkSize, static_cast<CheckSums::Algorithm>(checksum), extensions);
            QVERIFY(account->capabilities().tusSupport().isValid());
        }
        FakeTus server(account);
        auto store = openStore();
        TransferManager manager;
        if (resumable != QLatin1String("no store")) {
            manager.setResumeStore(store.get(), QStringLiteral("space"));
        }
        const auto [unused, path] = newSparseSource(size);
        ::close(unused);
        // a free name for the creations, the existing one for If-Match
        const QString target = ifMatch.isNull() ? QStringLiteral("new") : QStringLiteral("f");
        const auto outcome = uploadFile(manager, account, target, path, mtime, ifMatch.isNull() ? std::nullopt : std::optional<QString>(ifMatch), ifNoneMatchAny,
            resumable == QLatin1String("no parent") ? QString() : QStringLiteral("parent"));
        QCOMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(server.count("PUT"), expectTus ? 0 : 1);
        QCOMPARE(server.count("POST"), expectTus ? 1 : 0);
        QCOMPARE(fakeAm(account)->currentRemoteState().find(target)->contentSize, size);
        // both paths report the checksum sent, when one was
        QCOMPARE(outcome.checksum.isEmpty(), checksum == int(CheckSums::Algorithm::PARSE_ERROR));
        if (expectTus && maxChunkSize == 0) {
            // the whole file in the creation
            QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("POST")}));
        }
    }

    // the conditions behave alike on both paths: a taken name is 412 → VersionConflict, nothing written
    void testTusAndPutConditions()
    {
        FileInfo root;
        root.insert(QStringLiteral("taken"), 10_B, 'a');
        auto accountState = createDummyAccountWithFileSupport(root);
        auto account = accountState->account();
        auto am = fakeAm(account);
        am->setHonourIfMatch(true);
        setTusCapabilities(account, 100);
        FakeTus server(account);
        // the FakeAM knows no If-None-Match: as a server that checks it, a taken name gets 412
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            if (verb == "PUT" && request.rawHeader("If-None-Match") == "*" && am->currentRemoteState().find(getFilePathFromUrl(request.url()))) {
                return new FakeErrorReply(op, request, am, 412);
            }
            return nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const auto [small, smallPath] = newSource(QByteArray(50, 's'));
        const auto [large, largePath] = newSource(QByteArray(500, 'l'));
        ::close(small);
        ::close(large);
        const QString originalEtag = QString::fromUtf8(am->currentRemoteState().find(QStringLiteral("taken"))->etag);

        for (const auto &path : {smallPath, largePath}) {
            const bool tus = path == largePath;
            auto outcome = uploadFile(manager, account, QStringLiteral("taken"), path, 1, std::nullopt, /*ifNoneMatchAny=*/true);
            QCOMPARE(outcome.error.code, ErrorCode::VersionConflict);
            QCOMPARE(outcome.httpStatus, 412);
            QVERIFY(outcome.fdClosedAtCompletion);
            QCOMPARE(server.takeVerbs(), QStringList({tus ? QStringLiteral("POST") : QStringLiteral("PUT")}));
            QCOMPARE(am->currentRemoteState().find(QStringLiteral("taken"))->contentChar, 'a');
            QVERIFY(!store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("taken")));

            // If-Match goes with a PUT, large or small: a stale one fails, the current one replaces
            outcome = uploadFile(manager, account, QStringLiteral("taken"), path, 1, QStringLiteral("\"stale\""));
            QCOMPARE(outcome.error.code, ErrorCode::VersionConflict);
            QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("PUT")}));
            QCOMPARE(am->currentRemoteState().find(QStringLiteral("taken"))->contentChar, 'a');
        }
        auto outcome = uploadFile(manager, account, QStringLiteral("taken"), largePath, 1, originalEtag);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("PUT")}));
        QCOMPARE(am->currentRemoteState().find(QStringLiteral("taken"))->contentChar, 'l');
        QVERIFY(server.seen.isEmpty());
        QVERIFY(server.uploads.isEmpty());
    }

    void testTusResumeAfterDroppedPatch_data()
    {
        QTest::addColumn<bool>("reopen");
        QTest::newRow("same store") << false;
        QTest::newRow("store reopened, new manager") << true;
    }

    // the system issues the write again (also after a restart): the upload goes on where the server is
    void testTusResumeAfterDroppedPatch()
    {
        QFETCH(bool, reopen);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        int patches = 0;
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            return verb == "PATCH" && ++patches == 2 ? failWith(QNetworkReply::RemoteHostClosedError, op, request, fakeAm(account)) : nullptr;
        };
        auto store = openStore();
        auto manager = std::make_unique<TransferManager>();
        manager->setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(350);
        const auto [unused, path] = newSource(content);
        ::close(unused);

        auto outcome = uploadFile(*manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("POST"), QStringLiteral("PATCH@100"), QStringLiteral("PATCH@200")}));
        auto row = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        QVERIFY(row);
        QCOMPARE(row->offset, 200);
        QCOMPARE(row->size, 350);
        QCOMPARE(row->mtime, 1700000000);
        QCOMPARE(row->checksum, "SHA1:" + checksumOf(content, CheckSums::Algorithm::SHA1));
        QCOMPARE(row->uploadUrl.toString(), server.uploads.firstKey());
        QCOMPARE(row->resumes, 0);
        QVERIFY(!row->restarted);
        QVERIFY(qAbs(row->created - QDateTime::currentSecsSinceEpoch()) < 60);

        if (reopen) {
            manager.reset();
            store->close();
            store = openStore();
            QVERIFY(!store->isFresh());
            manager = std::make_unique<TransferManager>();
            manager->setResumeStore(store.get(), QStringLiteral("space"));
        }
        outcome = uploadFile(*manager, account, QStringLiteral("big.bin"), path);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("HEAD"), QStringLiteral("PATCH@200"), QStringLiteral("PATCH@300")}));
        QCOMPARE(server.uploads.size(), 1);
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
        QVERIFY(!store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin")));
    }

    void testTusStaleRowDropped_data()
    {
        QTest::addColumn<QString>("how");
        QTest::addColumn<QStringList>("secondVerbs");
        QTest::addColumn<ErrorCode>("secondError");
        // the server forgot the upload: the resume starts over at once
        QTest::newRow("404 on the resume") << QStringLiteral("404")
                                           << QStringList({QStringLiteral("HEAD"), QStringLiteral("POST"), QStringLiteral("PATCH@100"),
                                                  QStringLiteral("PATCH@200")})
                                           << ErrorCode::None;
        QTest::newRow("410 on the resume") << QStringLiteral("410")
                                           << QStringList({QStringLiteral("HEAD"), QStringLiteral("POST"), QStringLiteral("PATCH@100"),
                                                  QStringLiteral("PATCH@200")})
                                           << ErrorCode::None;
        // an offset beyond the file: fails, the next write starts anew
        QTest::newRow("ProtocolFailure") << QStringLiteral("protocol") << QStringList({QStringLiteral("HEAD")}) << ErrorCode::CannotSynchronize;
    }

    void testTusStaleRowDropped()
    {
        QFETCH(QString, how);
        QFETCH(QStringList, secondVerbs);
        QFETCH(ErrorCode, secondError);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        bool dropPatch = true;
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            auto *am = fakeAm(account);
            if (verb == "PATCH" && std::exchange(dropPatch, false)) {
                return failWith(QNetworkReply::RemoteHostClosedError, op, request, am);
            }
            if (verb == "HEAD" && how == QLatin1String("410")) {
                return new FakeErrorReply(op, request, am, 410);
            }
            if (verb == "HEAD" && how == QLatin1String("protocol")) {
                return new ScriptedReply(op, request, am, 200, {}, {{"Upload-Offset", "99999"}, {"Tus-Resumable", "1.0.0"}});
            }
            return nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(250);
        const auto [unused, path] = newSource(content);
        ::close(unused);
        auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QCOMPARE(uploadRowCount(), 1);
        server.takeVerbs();
        if (how == QLatin1String("404")) {
            server.uploads.clear();
        }

        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, secondError);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(server.takeVerbs(), secondVerbs);
        QCOMPARE(uploadRowCount(), 0);
        if (secondError == ErrorCode::None) {
            QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
            return;
        }
        // the next write starts anew
        server.hook = nullptr;
        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("POST"), QStringLiteral("PATCH@100"), QStringLiteral("PATCH@200")}));
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
    }

    // our own upload URL vanishing mid-way is not retried in the same call
    void testTus404OnAFreshUploadFails()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &) -> QNetworkReply * {
            if (verb == "PATCH") {
                server.uploads.clear();
            }
            return nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const auto [unused, path] = newSource(pseudoRandom(250));
        ::close(unused);
        const auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
        QCOMPARE(outcome.httpStatus, 404);
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("POST"), QStringLiteral("PATCH@100")}));
        QCOMPARE(uploadRowCount(), 0);
    }

    // a row of the same target with other content, or too old, is not resumed
    void testTusRowOfOtherContentOrExpired_data()
    {
        QTest::addColumn<QString>("change");
        QTest::newRow("size") << QStringLiteral("size");
        QTest::newRow("mtime") << QStringLiteral("mtime");
        QTest::newRow("checksum") << QStringLiteral("checksum");
        QTest::newRow("expired") << QStringLiteral("expired");
        QTest::newRow("pruned by setResumeStore") << QStringLiteral("pruned");
    }

    void testTusRowOfOtherContentOrExpired()
    {
        QFETCH(QString, change);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        int patches = 0;
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            return verb == "PATCH" && ++patches == 1 ? failWith(QNetworkReply::RemoteHostClosedError, op, request, fakeAm(account)) : nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        QByteArray content = pseudoRandom(250);
        const auto [unused, path] = newSource(content);
        ::close(unused);
        auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        server.takeVerbs();

        qint64 mtime = 1700000000;
        if (change == QLatin1String("size")) {
            content.append("more");
        } else if (change == QLatin1String("checksum")) {
            content[0] = static_cast<char>(content[0] ^ 1);
        } else if (change == QLatin1String("mtime")) {
            ++mtime;
        } else {
            auto row = *store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
            QVERIFY(row.expires > QDateTime::currentSecsSinceEpoch() + 7 * 24 * 3600 - 60);
            row.expires = QDateTime::currentSecsSinceEpoch() - 1;
            QVERIFY(store->saveUpload(row));
            if (change == QLatin1String("pruned")) {
                TransferManager other;
                other.setResumeStore(store.get(), QStringLiteral("other space"));
                QCOMPARE(uploadRowCount(), 0);
            }
        }
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(file.write(content), content.size());
        file.close();

        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path, mtime);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(server.takeVerbs().first(), QStringLiteral("POST"));
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
        QCOMPARE(uploadRowCount(), 0);
    }

    // a server that loses what it confirmed: each resume below the stored offset counts; after three the upload starts over once, then fails
    void testTusNoProgressGuardAcrossCalls()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        bool dropPatches = true;
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            const bool second = request.rawHeader("Upload-Offset") == "200";
            return verb == "PATCH" && second && dropPatches ? failWith(QNetworkReply::RemoteHostClosedError, op, request, fakeAm(account)) : nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(250);
        const auto [unused, path] = newSource(content);
        ::close(unused);
        const auto row = [&] { return store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin")); };
        const QStringList resumeVerbs({QStringLiteral("HEAD"), QStringLiteral("PATCH@100"), QStringLiteral("PATCH@200")});

        auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("POST"), QStringLiteral("PATCH@100"), QStringLiteral("PATCH@200")}));
        QCOMPARE(row()->offset, 200);
        QCOMPARE(row()->resumes, 0);
        for (int resume = 1; resume <= TransferManager::MaxResumesWithoutProgress; ++resume) {
            server.truncateAll(100);
            outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
            QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
            QCOMPARE(server.takeVerbs(), resumeVerbs);
            // the PATCH@100 took bytes, but not beyond what was confirmed before: no reset
            QCOMPARE(row()->resumes, resume);
            QCOMPARE(row()->offset, 200);
            QVERIFY(!row()->restarted);
        }
        // the fourth: a new upload
        const QUrl firstUrl = row()->uploadUrl;
        server.truncateAll(100);
        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("HEAD"), QStringLiteral("POST"), QStringLiteral("PATCH@100"), QStringLiteral("PATCH@200")}));
        QVERIFY(row()->restarted);
        QCOMPARE(row()->resumes, 0);
        QVERIFY(row()->uploadUrl != firstUrl);
        for (int resume = 1; resume <= TransferManager::MaxResumesWithoutProgress; ++resume) {
            server.truncateAll(100);
            outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
            QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
            QCOMPARE(row()->resumes, resume);
        }
        server.takeVerbs();
        // then it fails, and drops the row
        server.truncateAll(100);
        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("HEAD")}));
        QVERIFY(!row());

        // the next write starts anew and gets through
        dropPatches = false;
        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(server.takeVerbs().first(), QStringLiteral("POST"));
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
    }

    // dropped connections are no verdict on the upload: however often, it resumes, and never starts over
    void testTusNetworkFailuresDoNotCount()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        bool dropPatches = true;
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            return verb == "PATCH" && dropPatches ? failWith(QNetworkReply::RemoteHostClosedError, op, request, fakeAm(account)) : nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(250);
        const auto [unused, path] = newSource(content);
        ::close(unused);
        for (int call = 0; call < 3 * TransferManager::MaxResumesWithoutProgress; ++call) {
            const auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
            QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
            const auto row = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
            QVERIFY(row);
            QCOMPARE(row->resumes, 0);
            QVERIFY(!row->restarted);
        }
        QCOMPARE(server.count("POST"), 1);
        dropPatches = false;
        const auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(server.count("POST"), 1);
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
    }

    // TusUploadJob asks with a HEAD after each timeout, and would go on for ever: bounded, the row kept
    void testTusEveryPatchTimesOut()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            return verb == "PATCH" ? failWith(QNetworkReply::TimeoutError, op, request, fakeAm(account)) : nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(250);
        const auto [unused, path] = newSource(content);
        ::close(unused);
        auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(server.count("POST"), 1);
        QCOMPARE(server.count("PATCH"), TransferManager::MaxNetworkFailuresPerJob + 1);
        QCOMPARE(server.count("HEAD"), TransferManager::MaxNetworkFailuresPerJob + 1);
        auto row = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        QVERIFY(row);
        QCOMPARE(row->offset, 100);
        QCOMPARE(row->resumes, 0);
        QVERIFY(!row->restarted);
        QTest::qWait(50);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(manager.runningCount(), 0);

        // the next write resumes it
        server.hook = nullptr;
        server.takeVerbs();
        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("HEAD"), QStringLiteral("PATCH@100"), QStringLiteral("PATCH@200")}));
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
    }

    // TusUploadJob sends the same chunk again for ever: each PATCH that takes nothing counts
    void testTusServerTakesNothing()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        server.acceptLimit = 0;
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const auto [unused, path] = newSource(pseudoRandom(250));
        ::close(unused);
        const auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
        QVERIFY(outcome.fdClosedAtCompletion);
        // started over once
        QCOMPARE(server.count("POST"), 2);
        QCOMPARE(server.count("HEAD"), 0);
        QCOMPARE(server.count("PATCH"), 2 * (TransferManager::MaxResumesWithoutProgress + 1));
        QCOMPARE(uploadRowCount(), 0);
        QTest::qWait(50);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(manager.runningCount(), 0);
    }

    void testTusResumedUrlRefused_data()
    {
        QTest::addColumn<QByteArray>("verb");
        QTest::addColumn<int>("status");
        QTest::addColumn<ErrorCode>("expected");
        for (const QByteArray verb : {QByteArrayLiteral("HEAD"), QByteArrayLiteral("PATCH")}) {
            const auto name = [&](int status) { return QStringLiteral("%1 %2").arg(QString::fromUtf8(verb)).arg(status).toUtf8(); };
            // refused for good: dropped, started over at once
            QTest::newRow(name(403).constData()) << verb << 403 << ErrorCode::None;
            QTest::newRow(name(412).constData()) << verb << 412 << ErrorCode::None;
            QTest::newRow(name(400).constData()) << verb << 400 << ErrorCode::None;
            // the credentials' way, or worth asking again: kept
            QTest::newRow(name(401).constData()) << verb << 401 << ErrorCode::NotAuthenticated;
            QTest::newRow(name(423).constData()) << verb << 423 << ErrorCode::CannotSynchronize;
            QTest::newRow(name(429).constData()) << verb << 429 << ErrorCode::CannotSynchronize;
        }
        QTest::newRow("PATCH 409") << QByteArrayLiteral("PATCH") << 409 << ErrorCode::CannotSynchronize;
    }

    void testTusResumedUrlRefused()
    {
        QFETCH(QByteArray, verb);
        QFETCH(int, status);
        QFETCH(ErrorCode, expected);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        bool dropPatch = true;
        QString firstUrl;
        server.hook = [&](const QByteArray &seen, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            if (seen == "PATCH" && std::exchange(dropPatch, false)) {
                return failWith(QNetworkReply::RemoteHostClosedError, op, request, fakeAm(account));
            }
            // only the resumed URL is refused
            if (seen == verb && request.url().toString() == firstUrl) {
                return new FakeErrorReply(op, request, fakeAm(account), status);
            }
            return nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(250);
        const auto [unused, path] = newSource(content);
        ::close(unused);
        auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        firstUrl = server.uploads.firstKey();
        server.takeVerbs();

        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, expected);
        QVERIFY(outcome.fdClosedAtCompletion);
        const auto row = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        if (expected == ErrorCode::None) {
            QCOMPARE(server.count("POST"), 1);
            QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
            QVERIFY(!row);
        } else {
            QCOMPARE(outcome.httpStatus, status);
            QCOMPARE(server.count("POST"), 0);
            QVERIFY(row);
            QCOMPARE(row->uploadUrl.toString(), firstUrl);
            QCOMPARE(row->offset, 100);
        }
    }

    // the server's Upload-Expires caps the row's lifetime
    void testTusUploadExpires()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        bool dropPatch = true;
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            return verb == "PATCH" && std::exchange(dropPatch, false) ? failWith(QNetworkReply::RemoteHostClosedError, op, request, fakeAm(account)) : nullptr;
        };
        const auto httpDate = [](const QDateTime &time) {
            return QLocale::c().toString(time.toUTC(), QStringLiteral("ddd, dd MMM yyyy HH:mm:ss 'GMT'")).toLatin1();
        };
        const QDateTime inAnHour = QDateTime::currentDateTimeUtc().addSecs(3600);
        server.uploadExpires = httpDate(inAnHour);
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(250);
        const auto [unused, path] = newSource(content);
        ::close(unused);
        auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        auto row = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        QVERIFY(row);
        QCOMPARE(row->expires, inAnHour.toSecsSinceEpoch());

        // without it, the row's own lifetime
        QVERIFY(store->removeUpload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin")));
        server.uploadExpires.clear();
        dropPatch = true;
        server.takeVerbs();
        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        row = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        QVERIFY(row);
        QVERIFY(qAbs(row->expires - row->created - 7 * 24 * 3600) < 5);

        // past the server's expiry: not resumed
        row->expires = QDateTime::currentSecsSinceEpoch() - 1;
        QVERIFY(store->saveUpload(*row));
        server.takeVerbs();
        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(server.takeVerbs().first(), QStringLiteral("POST"));
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
    }

    void testTusParkedAndCredentialsRejected_data()
    {
        QTest::addColumn<bool>("signedOut");
        QTest::addColumn<ErrorCode>("expected");
        QTest::newRow("transient refresh failure") << false << ErrorCode::ServerUnreachable;
        QTest::newRow("signed out") << true << ErrorCode::NotAuthenticated;
    }

    // a PATCH parked for a credential refresh that fails ends the upload; the row stays for the next write
    void testTusParkedAndCredentialsRejected()
    {
        QFETCH(bool, signedOut);
        QFETCH(ErrorCode, expected);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        auto credentials = account->credentials();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        bool reject = true;
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            if (reject && verb == "PATCH") {
                Q_EMIT credentials->authenticationStarted();
                return new FakeErrorReply(op, request, fakeAm(account), 401);
            }
            return nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(250);
        const auto [fd, path] = newSource(content);
        UploadOutcome outcome;
        manager.upload(account, account->davUrl(), QStringLiteral("big.bin"), QStringLiteral("parent"), fd, 1700000000, std::nullopt, false,
            QStringLiteral("t"), resultRecorder(outcome, fd));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QCOMPARE(outcome.calls, 0);

        reject = false;
        if (signedOut) {
            static_cast<FakeCredentials *>(credentials)->setReady(false);
        }
        Q_EMIT credentials->authenticationFailed();
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, expected);
        QVERIFY(outcome.fdClosedAtCompletion);
        if (signedOut) {
            static_cast<FakeCredentials *>(credentials)->setReady(true);
        }
        QTest::qWait(50);
        QCOMPARE(outcome.calls, 1);
        const auto row = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        QVERIFY(row);
        QCOMPARE(row->offset, 100);

        server.takeVerbs();
        const auto resumed = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QVERIFY2(!resumed.error, qPrintable(resumed.error.message));
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("HEAD"), QStringLiteral("PATCH@100"), QStringLiteral("PATCH@200")}));
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
    }

    // a PATCH parked for a refresh that never ends: the watchdog ends the upload, the row stays
    void testTusWatchdogWhileParked()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        JobQueueGuard guard(account->jobQueue());
        setTusCapabilities(account, 100);
        FakeTus server(account);
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            if (verb == "PATCH") {
                guard.block();
                return new FakeErrorReply(op, request, fakeAm(account), 401);
            }
            return nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setTimeout(1s);
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const auto [fd, path] = newSource(pseudoRandom(250));
        UploadOutcome outcome;
        QElapsedTimer timer;
        timer.start();
        manager.upload(account, account->davUrl(), QStringLiteral("big.bin"), QStringLiteral("parent"), fd, 1700000000, std::nullopt, false,
            QStringLiteral("t"), resultRecorder(outcome, fd));
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 5000);
        QVERIFY(timer.elapsed() >= 1900);
        // the refresh never ended: still waiting for credentials
        QCOMPARE(outcome.error.code, ErrorCode::NotAuthenticated);
        QVERIFY(outcome.fdClosedAtCompletion);
        const auto row = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        QVERIFY(row);
        QCOMPARE(row->offset, 100);
        // the parked request went with the upload: releasing the queue resends nothing
        const int patches = server.count("PATCH");
        guard.unblock();
        QTest::qWait(50);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(server.count("PATCH"), patches);
    }

    // two uploads to the same target at once: the second doesn't touch the first one's row, and goes by PUT
    void testTusTargetInUse()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            return verb == "PATCH" ? new FakeHangingReply(op, request, fakeAm(account)) : nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const auto [fd, path] = newSource(pseudoRandom(250));
        UploadOutcome first;
        manager.upload(account, account->davUrl(), QStringLiteral("big.bin"), QStringLiteral("parent"), fd, 1700000000, std::nullopt, false,
            QStringLiteral("first"), resultRecorder(first, fd));
        QTRY_COMPARE(server.count("PATCH"), 1);
        const auto before = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        QVERIFY(before);

        const QByteArray other = pseudoRandom(300);
        const auto [unused, otherPath] = newSource(other);
        ::close(unused);
        const auto second = uploadFile(manager, account, QStringLiteral("big.bin"), otherPath);
        QVERIFY2(!second.error, qPrintable(second.error.message));
        QCOMPARE(server.count("POST"), 1);
        QCOMPARE(server.count("PUT"), 1);
        QCOMPARE(first.calls, 0);
        const auto after = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        QVERIFY(after);
        QCOMPARE(after->uploadUrl, before->uploadUrl);
        QCOMPARE(after->size, 250);
        manager.cancel(QStringLiteral("first"));
        QCOMPARE(first.error.code, ErrorCode::Cancelled);
    }

    void testTusCancelKeepsTheRow_data()
    {
        QTest::addColumn<QString>("how");
        QTest::newRow("cancel") << QStringLiteral("cancel");
        QTest::newRow("abortAll") << QStringLiteral("abortAll");
        QTest::newRow("destroy") << QStringLiteral("destroy");
    }

    void testTusCancelKeepsTheRow()
    {
        QFETCH(QString, how);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        bool hang = true;
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            return verb == "PATCH" && hang ? new FakeHangingReply(op, request, fakeAm(account)) : nullptr;
        };
        auto store = openStore();
        auto manager = std::make_unique<TransferManager>();
        manager->setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(250);
        const auto [fd, path] = newSource(content);
        const int baseline = openDescriptors() - 1;
        UploadOutcome outcome;
        manager->upload(account, account->davUrl(), QStringLiteral("big.bin"), QStringLiteral("parent"), fd, 1700000000, std::nullopt, false,
            QStringLiteral("t"), resultRecorder(outcome, fd));
        QTRY_COMPARE(server.count("PATCH"), 1);
        QCOMPARE(outcome.calls, 0);
        if (how == QLatin1String("cancel")) {
            manager->cancel(QStringLiteral("t"));
        } else if (how == QLatin1String("abortAll")) {
            manager->abortAll({ErrorCode::ServerUnreachable, QStringLiteral("stopped"), {}});
        } else {
            manager.reset();
        }
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, how == QLatin1String("abortAll") ? ErrorCode::ServerUnreachable : ErrorCode::Cancelled);
        QVERIFY(outcome.fdClosedAtCompletion);
        // the chunk's duplicate is closed too
        QTRY_COMPARE(openDescriptors(), baseline);
        const auto row = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        QVERIFY(row);
        QCOMPARE(row->offset, 100);
        QTest::qWait(50);
        QCOMPARE(outcome.calls, 1);

        // and the next write resumes
        hang = false;
        if (!manager) {
            manager = std::make_unique<TransferManager>();
            manager->setResumeStore(store.get(), QStringLiteral("space"));
        }
        server.takeVerbs();
        const auto resumed = uploadFile(*manager, account, QStringLiteral("big.bin"), path);
        QVERIFY2(!resumed.error, qPrintable(resumed.error.message));
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("HEAD"), QStringLiteral("PATCH@100"), QStringLiteral("PATCH@200")}));
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
    }

    void testTusErrors_data()
    {
        QTest::addColumn<QByteArray>("verb");
        QTest::addColumn<int>("status");
        QTest::addColumn<ErrorCode>("expected");
        QTest::addColumn<bool>("rowKept");
        // the creation answers as a PUT
        QTest::newRow("POST 404") << QByteArrayLiteral("POST") << 404 << ErrorCode::NoSuchItem << false;
        QTest::newRow("POST 409") << QByteArrayLiteral("POST") << 409 << ErrorCode::NoSuchItem << false;
        QTest::newRow("POST 412") << QByteArrayLiteral("POST") << 412 << ErrorCode::VersionConflict << false;
        QTest::newRow("POST 403") << QByteArrayLiteral("POST") << 403 << ErrorCode::NotPermitted << false;
        QTest::newRow("POST 507") << QByteArrayLiteral("POST") << 507 << ErrorCode::InsufficientQuota << false;
        QTest::newRow("POST 302") << QByteArrayLiteral("POST") << 302 << ErrorCode::ServerUnreachable << false;
        QTest::newRow("POST 503") << QByteArrayLiteral("POST") << 503 << ErrorCode::ServerUnreachable << false;
        // later requests: an offset conflict is retryable, the row stays for the next resume
        QTest::newRow("PATCH 409") << QByteArrayLiteral("PATCH") << 409 << ErrorCode::CannotSynchronize << true;
        QTest::newRow("PATCH 507") << QByteArrayLiteral("PATCH") << 507 << ErrorCode::InsufficientQuota << true;
        QTest::newRow("PATCH 503") << QByteArrayLiteral("PATCH") << 503 << ErrorCode::ServerUnreachable << true;
        QTest::newRow("PATCH 302") << QByteArrayLiteral("PATCH") << 302 << ErrorCode::ServerUnreachable << true;
    }

    void testTusErrors()
    {
        QFETCH(QByteArray, verb);
        QFETCH(int, status);
        QFETCH(ErrorCode, expected);
        QFETCH(bool, rowKept);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        server.hook = [&](const QByteArray &seenVerb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            if (seenVerb != verb) {
                return nullptr;
            }
            if (status == 302) {
                return new ScriptedReply(op, request, fakeAm(account), 302, {}, {{"Location", "https://portal.example/login"}});
            }
            return new FakeErrorReply(op, request, fakeAm(account), status);
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const auto [unused, path] = newSource(pseudoRandom(250));
        ::close(unused);
        const auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, expected);
        QCOMPARE(outcome.httpStatus, status);
        QVERIFY(outcome.etag.isEmpty());
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(uploadRowCount(), rowKept ? 1 : 0);
        QCOMPARE(server.count("PATCH"), verb == "PATCH" ? 1 : 0);
    }

    // the source is checked before every chunk: a change ends the upload
    void testTusSourceChangedBetweenChunks()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        const QByteArray content = pseudoRandom(350);
        const auto [unused, path] = newSource(content);
        ::close(unused);
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &) -> QNetworkReply * {
            if (verb == "POST") {
                QFile file(path);
                if (file.open(QIODevice::Append)) {
                    file.write("appended");
                }
            }
            return nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(server.count("PATCH"), 0);
        QVERIFY(server.dataOf(QStringLiteral("big.bin")).isEmpty());
        QTest::qWait(50);
        QCOMPARE(server.count("PATCH"), 0);
    }

    void testTusCompletionDestroysManager_data()
    {
        QTest::addColumn<bool>("success");
        QTest::newRow("success") << true;
        QTest::newRow("failure") << false;
    }

    // the completion runs inside the TusUploadJob's signal
    void testTusCompletionDestroysManager()
    {
        QFETCH(bool, success);
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        if (!success) {
            server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
                return verb == "PATCH" ? new FakeErrorReply(op, request, fakeAm(account), 500) : nullptr;
            };
        }
        auto store = openStore();
        auto manager = std::make_unique<TransferManager>();
        manager->setResumeStore(store.get(), QStringLiteral("space"));
        const auto [fd, path] = newSource(pseudoRandom(250));
        int calls = 0;
        Error error;
        manager->upload(account, account->davUrl(), QStringLiteral("big.bin"), QStringLiteral("parent"), fd, 1700000000, std::nullopt, false,
            QStringLiteral("t"), [&](const Error &e, const TransferManager::UploadResult &) {
                ++calls;
                error = e;
                manager.reset();
            });
        QTRY_COMPARE(calls, 1);
        QVERIFY(!manager);
        QCOMPARE(error.code, success ? ErrorCode::None : ErrorCode::CannotSynchronize);
        QTest::qWait(50);
        QCOMPARE(calls, 1);
    }
};

QTEST_GUILESS_MAIN(TestTransferManager)
#include "testtransfermanager.moc"
