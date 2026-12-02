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
        /// the Upload-Expires the creation reply carried (seconds since the epoch), 0 when none
        qint64 expiresAtCreate = 0;
    };
    /// A finished write to the remote tree, in the order the server completed them.
    struct Write
    {
        QString path;
        QByteArray data;
        bool tus = false;
        /// TUS: the upload URL
        QString url;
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
    QList<Write> writes;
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
    /// consulted for every POST, HEAD and PATCH the server answered (its effect is done); return a reply to replace the answer, as a reply lost on the way
    std::function<QNetworkReply *(const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &)> lostReply;

private:
    QNetworkReply *handle(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body)
    {
        auto *reply = serve(op, request, body);
        if (reply && lostReply) {
            const QByteArray verb = HttpLogger::requestVerb(op, request);
            if (auto *lost = lostReply(verb, op, request)) {
                delete reply;
                return lost;
            }
        }
        return reply;
    }

    QNetworkReply *serve(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body)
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
        if (verb == "PUT" && body) {
            writes.append({getFilePathFromUrl(request.url()), body->peek(body->bytesAvailable()), false, {}});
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
        if (!uploadExpires.isEmpty()) {
            auto date = QLocale::c().toDateTime(QString::fromLatin1(uploadExpires), QStringLiteral("ddd, dd MMM yyyy HH:mm:ss 'GMT'"));
            date.setTimeZone(QTimeZone::UTC);
            upload.expiresAtCreate = date.toSecsSinceEpoch();
        }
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
            writes.append({upload.path, upload.data, true, location});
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

QSet<int> openFds()
{
    QSet<int> fds;
    for (int fd = 0; fd < 4096; ++fd) {
        if (fcntl(fd, F_GETFD) != -1) {
            fds.insert(fd);
        }
    }
    return fds;
}

QString describeFd(int fd)
{
    char path[1024] = {};
    return fcntl(fd, F_GETPATH, path) == 0 ? QString::fromLocal8Bit(path) : QStringLiteral("?");
}

/** A seeded randomised scenario of resumable uploads through a TransferManager against FakeTus.
 *
 * The model: a few targets (name in one parent) whose local file changes between and during
 * uploads; the server's finished writes (FakeTus::writes) and its unfinished uploads; the store's
 * rows. Random faults per request, server-side faults between requests, cancels, aborts, manager
 * restarts, store reopens and concurrent uploads to one target. Every completion is checked against
 * the invariants (see checkCompletion()); then the faults stop and a retry must complete.
 *
 * Replay: the seed fixes the actions and faults; the threads that checksum the files make
 * the interleaving of completions with them only nearly deterministic.
 */
class TusFuzz
{
public:
    /// Which classes of fault a scenario has: the rest of the behaviour is the same.
    enum Profile {
        Network = 1, ///< drops, timeouts (also bursts), 5xx, lost replies, credential parking
        Refusals = 2, ///< 4xx replies
        ServerState = 4, ///< lost bytes, nothing taken, partial takes, forgotten uploads, bad offsets
        Expiry = 8, ///< Upload-Expires
        All = 15,
    };

    TusFuzz(quint32 seed, const QString &dir, int profile)
        : _seed(seed)
        , _rng(seed)
        , _dir(dir)
        , _profile(profile)
        , _accountState(createDummyAccountWithFileSupport({}))
    {
    }

    /** The requests whose reply the fault "reply lost" takes: a POST or PATCH, which FakeTus answers itself and so hands to
     * lostReply at once. Not a HEAD (it changes nothing: a lost reply is a plain drop), and not what the FakeAM answers (the
     * PUT, the SpacesManager's GET of the drives after a credential refresh): FakeTus never hands those to lostReply, and a
     * fault armed there fell on the next reply FakeTus answered, another request's, turning e.g. a refused resumed PATCH into
     * a dropped connection (testTusFuzzLosesOnlyRepliesFakeTusAnswers).
     */
    static bool losesReplyOf(const QByteArray &verb) { return verb == "POST" || verb == "PATCH"; }

    QString run(int steps)
    {
        _account = _accountState->account();
        _chunk = 40 + _rng.bounded(80);
        setTusCapabilities(_account, _chunk);
        _creds = static_cast<FakeCredentials *>(_account->credentials());
        _server = std::make_unique<FakeTus>(_account);
        _server->hook = [this](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) { return onRequest(verb, op, request); };
        _server->lostReply = [this](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) {
            return onReply(verb, op, request);
        };
        // one in six scenarios has no resume store: nothing may go with TUS
        _noStore = _rng.bounded(6) == 0;
        QDir().mkpath(_dir);
        _storePath = _dir + QStringLiteral("/items.db");
        if (!_noStore && !reopenStore()) {
            return _failure;
        }
        const int targets = 2 + _rng.bounded(2);
        for (int i = 0; i < targets; ++i) {
            Target t;
            t.name = QStringLiteral("file%1.bin").arg(i);
            t.path = _dir + QStringLiteral("/local-") + t.name;
            _targets.push_back(std::move(t));
        }
        for (int i = 0; i < targets; ++i) {
            if (!mutate(i, /*inPlace=*/false)) {
                return _failure;
            }
        }
        newManager();
        // a first upload without faults: the setup works, and the thread pool and the network layer are warm
        startCall(0, /*plain=*/true);
        if (!_failure.isEmpty() || !QTest::qWaitFor([&] { return _calls.front()->done > 0; }, 20000)) {
            fail(QStringLiteral("the first upload did not complete"));
            return _failure;
        }
        _calls.clear();
        trace(QStringLiteral("seed %1 profile %2 chunk %3 noStore %4 targets %5").arg(_seed).arg(_profile).arg(_chunk).arg(_noStore).arg(targets));

        for (int step = 0; step < steps && _failure.isEmpty(); ++step) {
            if (step % 8 == 0) {
                static constexpr int rates[] = {0, 0, 6, 12, 25};
                _rate = rates[_rng.bounded(5)];
            }
            act();
        }
        if (_failure.isEmpty()) {
            settle();
        }
        // whatever happened: nothing may be left running, descriptors included
        _manager.reset();
        QTest::qWait(20);
        for (const auto &c : _calls) {
            if (_failure.isEmpty() && c->done != 1) {
                fail(QStringLiteral("call %1 completed %2 times").arg(c->index).arg(c->done));
            }
        }
        // Only the local files count: Qt and the system open sockets, pipes and kqueues of their own on first use, at any
        // time. The sources and the chunks' duplicates of the run (the realpath: /private/var for /var) must all be closed.
        const QString localPrefix = QFileInfo(_dir).canonicalFilePath() + QStringLiteral("/local-");
        const auto leakedFiles = [&] {
            QStringList leaked;
            for (const int fd : openFds()) {
                const QString path = describeFd(fd);
                if (path.startsWith(localPrefix)) {
                    leaked.append(QStringLiteral("%1 %2").arg(fd).arg(path));
                }
            }
            return leaked;
        };
        if (!QTest::qWaitFor([&] { return leakedFiles().isEmpty(); }, 5000) && _failure.isEmpty()) {
            fail(QStringLiteral("descriptors leaked: %1").arg(leakedFiles().join(QStringLiteral(", "))));
        }
        _server->hook = nullptr;
        _server->lostReply = nullptr;
        return _failure;
    }

private:
    struct Target
    {
        QString name;
        QString path;
        qint64 versionId = 0;
        QByteArray data;
        QHash<qint64, QByteArray> history;
        /// bumps with each replacement of the file (a new inode); in-place changes keep it
        int inode = 0;
        /// something happened that makes a dropped row or a restart legitimate (cleared by a success)
        bool taint = false;
    };

    struct Call
    {
        int index = 0;
        int target = 0;
        int inode = 0;
        int fd = -1;
        QString transferId;
        qint64 versionId = 0;
        QByteArray data;
        QByteArray checksum;
        qint64 mtime = 0;
        bool ifMatch = false;
        bool ifNoneMatch = false;
        bool noParent = false;
        bool eligible = false;
        int parkingsAtStart = 0;
        Error lastError;
        /// the file was rewritten in place while the call was open: its content is any of versions
        bool unstable = false;
        QList<QByteArray> versions;
        bool overlapped = false;
        bool stopped = false; ///< ended by cancel, abort or the destruction of the manager
        int done = 0;
        int bound = 0;
        size_t seenAtStart = 0;
        qint64 startSecs = 0;
        std::optional<UploadRow> preRow;
        /// the row existed at the start, with this call's fingerprint, and won't expire for a while: the call resumes it
        bool resumes = false;
        /// ... and hadn't expired at the start
        bool mayResume = false;
    };

    static constexpr auto Space = "space";
    static constexpr auto Parent = "parent";

    QString space() const { return QString::fromLatin1(Space); }
    QString parent() const { return QString::fromLatin1(Parent); }

    void trace(const QString &line) { _trace.append(line); }

    void fail(const QString &message)
    {
        if (!_failure.isEmpty()) {
            return;
        }
        // OC_FP_TUS_FUZZ_TRACE=<file>: the whole trace, with every request, goes to the file
        const QString traceFile = qEnvironmentVariable("OC_FP_TUS_FUZZ_TRACE");
        if (!traceFile.isEmpty()) {
            QFile out(traceFile);
            if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                out.write((message + QLatin1Char('\n') + _trace.join(QLatin1Char('\n'))).toUtf8());
            }
        }
        _failure = QStringLiteral("seed %1: %2\n  last actions:\n    %3").arg(_seed).arg(message, _trace.mid(std::max<qsizetype>(0, _trace.size() - 30)).join(QStringLiteral("\n    ")));
    }

    bool reopenStore()
    {
        _store.reset();
        _store = std::make_unique<ItemStore>();
        const auto opened = _store->open(_storePath);
        if (!opened) {
            fail(QStringLiteral("the store did not open: %1").arg(opened.error()));
            return false;
        }
        return true;
    }

    void newManager()
    {
        const qint64 before = QDateTime::currentSecsSinceEpoch();
        _manager = std::make_unique<TransferManager>();
        _manager->setMaxConcurrent(1 + _rng.bounded(4));
        if (!_noStore) {
            _manager->setResumeStore(_store.get(), space());
            // setResumeStore() drops the expired rows
            for (const auto &t : _targets) {
                const auto row = _store->upload(space(), parent(), t.name);
                if (row && row->expires <= before) {
                    fail(QStringLiteral("an expired row of %1 survived the start of a manager (expires %2, now %3)").arg(t.name).arg(row->expires).arg(before));
                }
            }
        }
    }

    // ---- the local files

    qint64 pickVersion(Target &t, bool revert)
    {
        if (revert && t.history.size() > 1) {
            const auto keys = t.history.keys();
            for (int tries = 0; tries < 8; ++tries) {
                const qint64 id = keys.at(_rng.bounded(int(keys.size())));
                if (id != t.versionId) {
                    return id;
                }
            }
        }
        const qint64 id = ++_versionCounter;
        const qint64 sizes[] = {1, _chunk - 1, _chunk, _chunk + 1, _chunk + 1, 2 * _chunk - 1, 2 * _chunk, 2 * _chunk + 1, 2 * _chunk + 1, 3 * _chunk, 3 * _chunk + 1, 4 * _chunk + 7};
        const qint64 size = sizes[_rng.bounded(12)];
        QRandomGenerator content(quint32(id * 2654435761u) ^ _seed);
        QByteArray data(size, Qt::Uninitialized);
        for (auto &c : data) {
            c = static_cast<char>(content.bounded(256));
        }
        t.history.insert(id, data);
        return id;
    }

    /// Replaces the file by another version (a new inode, as a save does), or rewrites it in place.
    bool mutate(int ti, bool inPlace, bool revert = false)
    {
        Target &t = _targets[ti];
        const qint64 id = pickVersion(t, revert);
        const QByteArray &data = t.history[id];
        const QString dest = inPlace ? t.path : t.path + QStringLiteral(".new");
        QFile file(dest);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(data) != data.size() || !file.flush()
            || !file.setFileTime(QDateTime::fromSecsSinceEpoch(1600000000 + ++_fileClock), QFileDevice::FileModificationTime)) {
            fail(QStringLiteral("could not write %1").arg(dest));
            return false;
        }
        file.close();
        if (!inPlace) {
            if (::rename(QFile::encodeName(dest).constData(), QFile::encodeName(t.path).constData()) != 0) {
                fail(QStringLiteral("could not replace %1").arg(t.path));
                return false;
            }
            ++t.inode;
        } else {
            // the calls reading this inode now fail, and their rows go; one that hasn't started
            // yet (queued) uploads the new content, which is also all right
            t.taint = true;
            for (auto &c : _calls) {
                if (c->done == 0 && c->target == ti && c->inode == t.inode) {
                    c->unstable = true;
                    c->versions.append(data);
                }
            }
        }
        t.versionId = id;
        t.data = data;
        trace(QStringLiteral("%1 %2 -> version %3 (%4 bytes)").arg(inPlace ? QStringLiteral("rewrite") : QStringLiteral("replace"), t.name).arg(id).arg(data.size()));
        return true;
    }

    void taintAll()
    {
        for (auto &t : _targets) {
            t.taint = true;
        }
    }

    // ---- the calls

    int activeCount() const
    {
        return int(std::count_if(_calls.cbegin(), _calls.cend(), [](const auto &c) { return c->done == 0; }));
    }

    Call *callById(const QString &id) const
    {
        for (const auto &c : _calls) {
            if (c->transferId == id) {
                return c.get();
            }
        }
        return nullptr;
    }

    QByteArray checksumHeaderOf(const QByteArray &data) { return "SHA1:" + checksumOf(data, CheckSums::Algorithm::SHA1); }

    void startCall(int ti, bool plain = false)
    {
        Target &t = _targets[ti];
        auto owned = std::make_unique<Call>();
        Call *c = owned.get();
        _calls.push_back(std::move(owned));
        c->index = int(_calls.size()) - 1;
        c->target = ti;
        c->inode = t.inode;
        c->transferId = QStringLiteral("call%1").arg(c->index);
        c->versionId = t.versionId;
        c->data = t.data;
        c->versions.append(c->data);
        c->checksum = checksumHeaderOf(c->data);
        c->mtime = 1700000000 + c->versionId;
        if (!plain) {
            c->ifMatch = _rng.bounded(100) < 8;
            c->ifNoneMatch = !c->ifMatch && _rng.bounded(100) < 12;
            c->noParent = _rng.bounded(100) < 5;
            if (_rng.bounded(100) < 6) {
                c->mtime = 0;
            }
        }
        c->eligible = !_noStore && !c->noParent && !c->ifMatch && c->mtime > 0 && c->data.size() > _chunk;
        c->fd = ::open(QFile::encodeName(t.path).constData(), O_RDONLY);
        if (c->fd < 0) {
            fail(QStringLiteral("could not open %1").arg(t.path));
            return;
        }
        c->startSecs = QDateTime::currentSecsSinceEpoch();
        c->parkingsAtStart = _parkings;
        c->seenAtStart = _server->seen.size();
        if (_store) {
            c->preRow = _store->upload(space(), parent(), t.name);
            const auto &row = c->preRow;
            c->mayResume = c->eligible && row && row->size == c->data.size() && row->mtime == c->mtime && row->checksum == c->checksum
                && row->expires > c->startSecs && row->uploadUrl.isValid();
            c->resumes = c->mayResume && row->expires > c->startSecs + 3;
        }
        const qint64 chunks = (c->data.size() + _chunk - 1) / _chunk;
        const int own = int(8 * (chunks + 2 * (TransferManager::MaxNetworkFailuresPerJob + 2)) + 40);
        c->bound = own;
        for (const auto &other : _calls) {
            if (other.get() != c && other->done == 0) {
                other->overlapped = true;
                other->bound += own;
                c->overlapped = true;
                c->bound += other->bound;
            }
        }
        trace(QStringLiteral("start %1 %2 v%3 (%4 bytes)%5%6%7%8%9")
                  .arg(c->transferId, t.name)
                  .arg(c->versionId)
                  .arg(c->data.size())
                  .arg(c->ifMatch ? QStringLiteral(" If-Match") : QString(), c->ifNoneMatch ? QStringLiteral(" If-None-Match") : QString(),
                      c->noParent ? QStringLiteral(" no-parent") : QString(), c->mtime == 0 ? QStringLiteral(" mtime0") : QString(),
                      c->resumes ? QStringLiteral(" resumes@%1").arg(c->preRow->offset) : QString()));
        const int fd = c->fd;
        _manager->upload(_account, _account->davUrl(), t.name, c->noParent ? QString() : parent(), fd, c->mtime,
            c->ifMatch ? std::optional<QString>(QStringLiteral("e1")) : std::nullopt, c->ifNoneMatch, c->transferId,
            [this, c](const Error &error, const TransferManager::UploadResult &result) { completed(*c, error, result); });
    }

    // ---- the server's side

    void updatePeaks()
    {
        for (auto it = _server->uploads.cbegin(); it != _server->uploads.cend(); ++it) {
            auto &peak = _peak[it.key()];
            peak = std::max<qint64>(peak, it->data.size());
        }
    }

    bool isResumedUrl(const QString &url) const
    {
        return std::any_of(_calls.cbegin(), _calls.cend(), [&](const auto &c) { return c->done == 0 && c->resumes && c->preRow->uploadUrl.toString() == url; });
    }

    QNetworkReply *onRequest(const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request)
    {
        auto *am = fakeAm(_account);
        const QString url = request.url().toString();
        updatePeaks();
        if (qEnvironmentVariableIsSet("OC_FP_TUS_FUZZ_TRACE")) {
            trace(QStringLiteral("  request %1 ...%2 offset %3 length %4").arg(QString::fromLatin1(verb), url.right(6), QString::fromLatin1(request.rawHeader("Upload-Offset")),
                QString::fromLatin1(request.rawHeader("Content-Length"))));
        }
        if (_lose != QNetworkReply::NoError) {
            // a lost reply is armed only for a reply FakeTus answers, which takes it at once (losesReplyOf())
            fail(QStringLiteral("the lost reply armed for an earlier request would fall on this %1 ...%2").arg(QString::fromLatin1(verb), url.right(6)));
            _lose = QNetworkReply::NoError;
        }
        if (_server->seen.size() > 30000 && !_runaway) {
            _runaway = true;
            fail(QStringLiteral("runaway: %1 requests").arg(_server->seen.size()));
            QMetaObject::invokeMethod(_manager.get(), [this] { _manager->abortAll({ErrorCode::ServerUnreachable, QStringLiteral("runaway"), {}}); }, Qt::QueuedConnection);
        }
        if (_runaway) {
            return new FakeErrorReply(op, request, am, 500);
        }
        if (_armedInPlace >= 0 && verb != "PUT") {
            // after the body of this request was read: the next chunk finds the file changed
            const int ti = std::exchange(_armedInPlace, -1);
            mutate(ti, /*inPlace=*/true, /*revert=*/_rng.bounded(3) == 0);
        }
        if (_window > 0 && --_window == 0) {
            _server->acceptLimit = -1;
        }
        if (!_faults) {
            return nullptr;
        }
        if (_burst > 0 && (verb == "HEAD" || verb == "PATCH")) {
            --_burst;
            if (verb == "PATCH" && _rng.bounded(2) == 0) {
                _lose = QNetworkReply::TimeoutError;
                return nullptr;
            }
            return failWith(QNetworkReply::TimeoutError, op, request, am);
        }
        if ((_profile & Refusals) && (verb == "HEAD" || verb == "PATCH") && isResumedUrl(url) && !_resumeRefused.contains(url) && _rng.bounded(100) < 40) {
            // the server refuses the upload URL a call resumes: the row must go, and the upload start over
            _resumeRefused.insert(url);
            const int status = std::array<int, 5>{400, 403, 403, 412, 410}[_rng.bounded(5)];
            _injected412 = _injected412 || status == 412;
            trace(QStringLiteral("fault: the resumed %1 ...%2 is refused with %3").arg(QString::fromLatin1(verb), url.right(6)).arg(status));
            _refused.insert(url);
            taintAll();
            return new FakeErrorReply(op, request, am, status);
        }
        if (_rng.bounded(100) >= _rate) {
            return nullptr;
        }
        QList<int> kinds;
        if (_profile & Network) {
            kinds << 0 << 1 << 2 << 3 << 4 << 5;
        }
        if (_profile & Refusals) {
            kinds << 6 << 6;
        }
        if ((_profile & ServerState) && verb != "POST") {
            kinds << 7;
        }
        if (kinds.isEmpty()) {
            return nullptr;
        }
        switch (kinds.at(_rng.bounded(int(kinds.size())))) {
        case 0:
            trace(QStringLiteral("fault: %1 dropped").arg(QString::fromLatin1(verb)));
            return failWith(QNetworkReply::RemoteHostClosedError, op, request, am);
        case 1:
            trace(QStringLiteral("fault: %1 times out").arg(QString::fromLatin1(verb)));
            return failWith(QNetworkReply::TimeoutError, op, request, am);
        case 2: {
            const int status = std::array<int, 3>{500, 502, 503}[_rng.bounded(3)];
            trace(QStringLiteral("fault: %1 -> %2").arg(QString::fromLatin1(verb)).arg(status));
            return new FakeErrorReply(op, request, am, status);
        }
        case 3: {
            if (verb == "HEAD") {
                return nullptr;
            }
            // applied, the answer lost (drawn for every other verb, as before)
            const auto lost = _rng.bounded(2) ? QNetworkReply::TimeoutError : QNetworkReply::RemoteHostClosedError;
            if (!losesReplyOf(verb)) {
                return nullptr;
            }
            _lose = lost;
            trace(QStringLiteral("fault: reply to %1 lost").arg(QString::fromLatin1(verb)));
            return nullptr;
        }
        case 4:
            if (_parked) {
                return nullptr;
            }
            trace(QStringLiteral("fault: %1 parked for a credential refresh").arg(QString::fromLatin1(verb)));
            _parked = true;
            ++_parkings;
            _parkedSteps = 1 + _rng.bounded(6);
            Q_EMIT _creds->authenticationStarted();
            return new FakeErrorReply(op, request, am, 401);
        case 5:
            _burst = 3 + _rng.bounded(12);
            trace(QStringLiteral("fault: a burst of %1 timeouts").arg(_burst));
            return failWith(QNetworkReply::TimeoutError, op, request, am);
        case 6: {
            const int status = std::array<int, 9>{400, 401, 403, 404, 409, 410, 412, 423, 429}[_rng.bounded(9)];
            trace(QStringLiteral("fault: %1 %2 -> %3").arg(QString::fromLatin1(verb), url.right(8)).arg(status));
            _injected412 = _injected412 || status == 412;
            if (status == 401) {
                // the job sends a request that got a 401 again (up to its retries)
                ++_parkings;
            }
            const bool dropsTheRow = !(status == 401 || status == 409 || status == 423 || status == 429);
            if (verb != "POST" && dropsTheRow && (status == 404 || status == 410 || isResumedUrl(url))) {
                // a resumed URL refused, or an upload the server doesn't have: never resumed again
                _refused.insert(url);
                taintAll();
            }
            return new FakeErrorReply(op, request, am, status);
        }
        default: {
            // an offset beyond the file
            trace(QStringLiteral("fault: %1 answers an offset beyond the file").arg(QString::fromLatin1(verb)));
            taintAll();
            return new ScriptedReply(op, request, am, verb == "HEAD" ? 200 : 204, {},
                {{"Upload-Offset", QByteArray::number(1000000)}, {"Upload-Length", QByteArray::number(1000000)}, {"Tus-Resumable", "1.0.0"}});
        }
        }
    }

    QNetworkReply *onReply(const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request)
    {
        if (_lose == QNetworkReply::NoError || verb == "PUT") {
            return nullptr;
        }
        return failWith(std::exchange(_lose, QNetworkReply::NoError), op, request, fakeAm(_account));
    }

    void loseBytes()
    {
        updatePeaks();
        QList<QString> open;
        for (auto it = _server->uploads.cbegin(); it != _server->uploads.cend(); ++it) {
            if (!it->done && it->data.size() > 0) {
                open.append(it.key());
            }
        }
        if (open.isEmpty()) {
            return;
        }
        auto &upload = _server->uploads[open.at(_rng.bounded(int(open.size())))];
        const qint64 keep = _rng.bounded(int(upload.data.size()));
        trace(QStringLiteral("server loses bytes: %1 -> %2").arg(upload.data.size()).arg(keep));
        upload.data.truncate(keep);
        taintAll();
    }

    void forgetUpload()
    {
        updatePeaks();
        QList<QString> open;
        for (auto it = _server->uploads.cbegin(); it != _server->uploads.cend(); ++it) {
            if (!it->done) {
                open.append(it.key());
            }
        }
        if (open.isEmpty()) {
            return;
        }
        const QString url = open.at(_rng.bounded(int(open.size())));
        trace(QStringLiteral("server forgets the upload ...%1").arg(url.right(6)));
        _server->uploads.remove(url);
        _killed.insert(url);
        taintAll();
    }

    void resolveParking()
    {
        if (!_parked) {
            return;
        }
        _parked = false;
        if (_rng.bounded(2) == 0) {
            trace(QStringLiteral("credentials refreshed"));
            Q_EMIT _creds->fetched();
        } else {
            const bool signedOut = _rng.bounded(2) == 0;
            trace(QStringLiteral("credential refresh failed%1").arg(signedOut ? QStringLiteral(" (signed out)") : QString()));
            if (signedOut) {
                _creds->setReady(false);
            }
            Q_EMIT _creds->authenticationFailed();
            _creds->setReady(true);
        }
    }

    // ---- the actions

    void act()
    {
        if (_parked && --_parkedSteps <= 0) {
            resolveParking();
        }
        const int roll = _rng.bounded(100);
        const int active = activeCount();
        if (roll < 34) {
            if (active < 6) {
                // often the target of a running upload: concurrent uploads to one target
                int ti = _rng.bounded(int(_targets.size()));
                for (const auto &c : _calls) {
                    if (c->done == 0 && _rng.bounded(100) < 40) {
                        ti = c->target;
                        break;
                    }
                }
                startCall(ti);
            }
        } else if (roll < 58) {
            QTest::qWait(1 + _rng.bounded(4));
        } else if (roll < 64) {
            mutate(_rng.bounded(int(_targets.size())), false, _rng.bounded(2) == 0);
        } else if (roll < 67) {
            _armedInPlace = _rng.bounded(int(_targets.size()));
            trace(QStringLiteral("armed: rewrite %1 at the next request").arg(_targets[_armedInPlace].name));
        } else if (roll < 71) {
            for (const auto &c : _calls) {
                if (c->done == 0 && _rng.bounded(100) < 50) {
                    trace(QStringLiteral("cancel %1").arg(c->transferId));
                    c->stopped = true;
                    _manager->cancel(c->transferId);
                    break;
                }
            }
        } else if (roll < 73) {
            trace(QStringLiteral("abortAll"));
            for (const auto &c : _calls) {
                c->stopped = c->stopped || c->done == 0;
            }
            _manager->abortAll({ErrorCode::ServerUnreachable, QStringLiteral("abort"), {}});
        } else if (roll < 77) {
            restart();
        } else if (roll < 81) {
            if (_profile & ServerState) {
                loseBytes();
            }
        } else if (roll < 84) {
            if (_profile & ServerState) {
                if (_rng.bounded(2) == 0) {
                    _server->acceptLimit = 0;
                    taintAll();
                } else {
                    _server->acceptLimit = std::max<qint64>(_chunk / 4, 1) + _rng.bounded(int(_chunk / 2));
                }
                _window = 1 + _rng.bounded(14);
                trace(QStringLiteral("server takes %1 bytes for %2 requests").arg(_server->acceptLimit).arg(_window));
            }
        } else if (roll < 88) {
            if (_profile & Expiry) {
                const auto httpDate = [](qint64 offsetSecs) {
                    return QLocale::c().toString(QDateTime::currentDateTimeUtc().addSecs(offsetSecs), QStringLiteral("ddd, dd MMM yyyy HH:mm:ss 'GMT'")).toLatin1();
                };
                switch (_rng.bounded(4)) {
                case 0:
                    _server->uploadExpires.clear();
                    break;
                case 1:
                    _server->uploadExpires = httpDate(-600);
                    break;
                case 2:
                    _server->uploadExpires = httpDate(3600);
                    break;
                default:
                    _server->uploadExpires = httpDate(30 * 24 * 3600);
                    break;
                }
                trace(QStringLiteral("Upload-Expires: %1").arg(QString::fromLatin1(_server->uploadExpires)));
            }
        } else if (roll < 91) {
            if (_profile & ServerState) {
                forgetUpload();
            }
        } else if (roll < 95) {
            resolveParking();
        } else {
            QTest::qWait(2);
        }
        // let the replies run, then check what the last completions left
        QTest::qWait(1);
        if (qEnvironmentVariableIsSet("OC_FP_TUS_FUZZ_TRACE")) {
            const auto fds = openFds();
            if (fds != _lastFds) {
                QStringList delta;
                for (const int fd : fds - _lastFds) {
                    delta.append(QStringLiteral("+%1 %2").arg(fd).arg(describeFd(fd)));
                }
                for (const int fd : _lastFds - fds) {
                    delta.append(QStringLiteral("-%1").arg(fd));
                }
                trace(QStringLiteral("  descriptors: %1").arg(delta.join(QLatin1Char(' '))));
                _lastFds = fds;
            }
        }
    }

    void restart()
    {
        trace(QStringLiteral("restart"));
        for (const auto &c : _calls) {
            c->stopped = c->stopped || c->done == 0;
        }
        // completes every pending transfer with Cancelled
        _manager.reset();
        if (!_noStore && _rng.bounded(2) == 0) {
            trace(QStringLiteral("store reopened"));
            _store->close();
            if (!reopenStore()) {
                return;
            }
        }
        newManager();
    }

    /// The faults stop; every target is uploaded again until it completes.
    void settle()
    {
        trace(QStringLiteral("faults stop"));
        _faults = false;
        _armedInPlace = -1;
        _burst = 0;
        _lose = QNetworkReply::NoError;
        _server->acceptLimit = -1;
        _server->uploadExpires.clear();
        _window = 0;
        if (_parked) {
            _parked = false;
            Q_EMIT _creds->fetched();
        }
        // what is running ends first
        QTest::qWaitFor([&] { return activeCount() == 0; }, 20000);
        if (activeCount() != 0) {
            fail(QStringLiteral("%1 uploads still running 20 s after the faults stopped").arg(activeCount()));
            return;
        }
        // a fresh manager, as after a restart: the rows are all there is
        restart();
        for (int ti = 0; ti < int(_targets.size()) && _failure.isEmpty(); ++ti) {
            bool completed = false;
            for (int attempt = 0; attempt < 4 && !completed && _failure.isEmpty(); ++attempt) {
                startCall(ti, /*plain=*/true);
                Call *c = _calls.back().get();
                if (!_failure.isEmpty()) {
                    return;
                }
                if (!QTest::qWaitFor([&] { return c->done > 0; }, 20000)) {
                    fail(QStringLiteral("the retry of %1 did not complete in 20 s").arg(_targets[ti].name));
                    return;
                }
                completed = c->lastError.code == ErrorCode::None;
            }
            if (!completed && _failure.isEmpty()) {
                fail(QStringLiteral("%1 did not complete in 4 retries after the faults stopped").arg(_targets[ti].name));
            }
            if (_failure.isEmpty()) {
                // the local file and the server agree
                const auto *info = fakeAm(_account)->currentRemoteState().find(_targets[ti].name);
                if (!info || _lastWriteOf(_targets[ti].name) != _targets[ti].data) {
                    fail(QStringLiteral("after the retries the server's %1 is not the local file").arg(_targets[ti].name));
                }
            }
        }
    }

    QByteArray _lastWriteOf(const QString &path) const
    {
        for (auto it = _server->writes.crbegin(); it != _server->writes.crend(); ++it) {
            if (it->path == path) {
                return it->data;
            }
        }
        return {};
    }

    // ---- the invariants

    void completed(Call &c, const Error &error, const TransferManager::UploadResult &result)
    {
        ++c.done;
        c.lastError = error;
        if (c.done > 1) {
            fail(QStringLiteral("%1 completed twice").arg(c.transferId));
            return;
        }
        trace(QStringLiteral("completed %1: code %2 http %3").arg(c.transferId).arg(int(error.code)).arg(result.httpStatus));
        if (c.fd >= 0 && !isClosed(c.fd)) {
            fail(QStringLiteral("%1: the descriptor is open at the completion").arg(c.transferId));
        }
        updatePeaks();
        Target &t = _targets[c.target];

        // requests of this call (all of the overlapping ones, for an overlapping call)
        int posts = 0;
        int heads = 0;
        int patches = 0;
        int puts = 0;
        bool touchedPreRow = false;
        for (qsizetype i = qsizetype(c.seenAtStart); i < _server->seen.size(); ++i) {
            const auto &s = _server->seen.at(i);
            posts += s.verb == "POST";
            heads += s.verb == "HEAD";
            patches += s.verb == "PATCH";
            puts += s.verb == "PUT";
            touchedPreRow = touchedPreRow || (c.preRow && s.verb != "POST" && s.verb != "PUT" && s.request.url() == c.preRow->uploadUrl);
        }
        const int requests = posts + heads + patches + puts;
        if (requests > c.bound) {
            fail(QStringLiteral("%1: %2 requests in one call (bound %3)").arg(c.transferId).arg(requests).arg(c.bound));
        }

        const bool success = error.code == ErrorCode::None;
        if (c.unstable) {
            // what it sent depends on when it started: only the content invariants hold
            c.overlapped = true;
        }
        if (success) {
            if (result.httpStatus / 100 != 2) {
                fail(QStringLiteral("%1: success with http %2").arg(c.transferId).arg(result.httpStatus));
            }
            // the server held what the call sent, in one piece, and the result's checksum is that of it
            const auto isOurs = [&](const QByteArray &data) { return c.versions.contains(data); };
            bool written = false;
            bool checksumOk = false;
            for (const auto &w : std::as_const(_server->writes)) {
                if (w.path == t.name && isOurs(w.data)) {
                    written = true;
                    checksumOk = checksumOk || result.checksum == checksumHeaderOf(w.data);
                }
            }
            if (!written) {
                fail(QStringLiteral("%1: success, but the server never held version %2 of %3 (or another it was open on)").arg(c.transferId).arg(c.versionId).arg(t.name));
            } else if (!checksumOk) {
                fail(QStringLiteral("%1: the result's checksum %2 is not that of the bytes sent").arg(c.transferId, QString::fromLatin1(result.checksum)));
            }
            // W5-A review 2: a resumed upload the server already held whole is no success (testTusResumedUploadAlreadyCompleteIsNotVerified)
            if (!c.overlapped && posts == 0 && patches == 0 && puts == 0) {
                fail(QStringLiteral("%1: a success without a byte sent").arg(c.transferId));
            }
            if (!c.overlapped && (!isOurs(_lastWriteOf(t.name)) || result.checksum != checksumHeaderOf(_lastWriteOf(t.name)))) {
                fail(QStringLiteral("%1: success, but the server's %2 is not version %3 (a stale completion)").arg(c.transferId, t.name).arg(c.versionId));
            }
        } else {
            if (!result.etag.isEmpty() || !result.fileId.isEmpty() || !result.checksum.isEmpty()) {
                fail(QStringLiteral("%1: a failure with a result: etag '%2' fileId '%3' checksum '%4'")
                         .arg(c.transferId, result.etag, result.fileId, QString::fromLatin1(result.checksum)));
            }
            if (error.code == ErrorCode::VersionConflict && !c.ifNoneMatch && !_injected412) {
                fail(QStringLiteral("%1: VersionConflict without a condition").arg(c.transferId));
            }
            if (error.code == ErrorCode::Cancelled && !c.stopped) {
                fail(QStringLiteral("%1: Cancelled, but nobody cancelled it").arg(c.transferId));
            }
        }

        // rows
        if (_store) {
            // a resumed upload found complete on the HEAD alone ends with CannotSynchronize and drops its row: that is its cause
            const bool foundComplete = !success && error.code == ErrorCode::CannotSynchronize && posts == 0 && patches == 0 && puts == 0 && heads > 0;
            checkRows(c, t, success, posts, heads + patches, touchedPreRow, foundComplete);
        }
        if (!c.overlapped) {
            if (!c.eligible && (posts + heads + patches) > 0) {
                fail(QStringLiteral("%1: not resumable (store %2, parent %3, If-Match %4, mtime %5, size %6) but sent TUS requests")
                         .arg(c.transferId)
                         .arg(!_noStore)
                         .arg(!c.noParent)
                         .arg(c.ifMatch)
                         .arg(c.mtime)
                         .arg(c.data.size()));
            }
            if (c.eligible && puts > 0) {
                fail(QStringLiteral("%1: a resumable upload went with PUT").arg(c.transferId));
            }
            // (a request parked for a credential refresh and sent again is seen twice)
            if (posts > 1 && !t.taint && _parkings == c.parkingsAtStart) {
                fail(QStringLiteral("%1: %2 POSTs for one call without any cause").arg(c.transferId).arg(posts));
            }
            // a server that takes nothing explains the next uploads' dropped rows (the no-progress guard) for as long as it does:
            // a success meanwhile (a PUT, or a call that started before) doesn't end that
            if (success && !(_window > 0 && _server->acceptLimit == 0)) {
                t.taint = false;
            }
        }
        // what this call asked for is settled, however it ended (a cancelled call never saw its refusal)
        for (qsizetype i = qsizetype(c.seenAtStart); i < _server->seen.size(); ++i) {
            _refused.remove(_server->seen.at(i).request.url().toString());
        }
    }

    void checkRows(const Call &c, const Target &t, bool success, int posts, int nonPost, bool touchedPreRow, bool foundComplete)
    {
        const auto row = _store->upload(space(), parent(), t.name);
        if (row) {
            const auto url = row->uploadUrl.toString();
            if (row->expires > row->created + 7 * 24 * 3600 + 1) {
                fail(QStringLiteral("%1: the row expires %2 s after its creation").arg(c.transferId).arg(row->expires - row->created));
            }
            const auto upload = _server->uploads.constFind(url);
            if (upload != _server->uploads.cend() && upload->expiresAtCreate > 0 && row->expires > upload->expiresAtCreate) {
                fail(QStringLiteral("%1: the row expires at %2, after the server's Upload-Expires %3").arg(c.transferId).arg(row->expires).arg(upload->expiresAtCreate));
            }
            if (upload == _server->uploads.cend() && !_killed.contains(url)) {
                fail(QStringLiteral("%1: the row's upload %2 is unknown to the server").arg(c.transferId, url));
            }
            if (row->offset > _peak.value(url)) {
                fail(QStringLiteral("%1: the row's offset %2 is beyond what the server ever held (%3)").arg(c.transferId).arg(row->offset).arg(_peak.value(url)));
            }
            if (!c.overlapped && !c.stopped && _refused.contains(url)) {
                fail(QStringLiteral("%1: the row still has %2, which the server refused").arg(c.transferId, url));
            }
        }
        if (c.overlapped) {
            return;
        }
        const bool sameFingerprint = row && row->size == c.data.size() && row->mtime == c.mtime && row->checksum == c.checksum;
        if (success && c.eligible && sameFingerprint) {
            fail(QStringLiteral("%1: the upload completed, its row is still there").arg(c.transferId));
        }
        if (row && !sameFingerprint && (posts + nonPost) > 0) {
            fail(QStringLiteral("%1: a row of another file version outlives an upload of this one").arg(c.transferId));
        }
        if (c.eligible && !success && !t.taint && !row && (c.resumes || nonPost > 0) && !foundComplete) {
            fail(QStringLiteral("%1: the row of resumable progress is gone after a failure (code %2) without any cause").arg(c.transferId).arg(int(c.lastError.code)));
        }
        if (c.preRow && !c.mayResume && touchedPreRow) {
            fail(QStringLiteral("%1: the call resumed a row that had expired or was of other content").arg(c.transferId));
        }
    }

    quint32 _seed;
    QRandomGenerator _rng;
    QString _dir;
    int _profile;
    decltype(createDummyAccountWithFileSupport({})) _accountState;
    Account *_account = nullptr;
    FakeCredentials *_creds = nullptr;
    std::unique_ptr<FakeTus> _server;
    std::unique_ptr<ItemStore> _store;
    std::unique_ptr<TransferManager> _manager;
    QString _storePath;
    bool _noStore = false;
    qint64 _chunk = 100;
    std::vector<Target> _targets;
    std::vector<std::unique_ptr<Call>> _calls;
    QStringList _trace;
    QString _failure;
    qint64 _versionCounter = 0;
    qint64 _fileClock = 0;
    // faults
    bool _faults = true;
    int _rate = 0;
    int _burst = 0;
    int _window = 0;
    int _armedInPlace = -1;
    bool _parked = false;
    int _parkings = 0;
    int _parkedSteps = 0;
    bool _runaway = false;
    bool _injected412 = false;
    QNetworkReply::NetworkError _lose = QNetworkReply::NoError;
    QSet<QString> _refused;
    QSet<QString> _resumeRefused;
    QSet<QString> _killed;
    QSet<int> _lastFds;
    QHash<QString, qint64> _peak;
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

    // The answer to the last chunk is lost, so the row stays although the server holds the whole file. The name is overwritten meanwhile. The write
    // of the same content that the row fits resumes by a HEAD that says "complete": no success (W5-A review 2; it was one, unverified), as nothing
    // tells whether the server still holds it. CannotSynchronize, the row dropped; the next call uploads anew.
    void testTusResumedUploadAlreadyCompleteIsNotVerified()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        int patches = 0;
        server.lostReply = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            return verb == "PATCH" && ++patches == 2 ? failWith(QNetworkReply::RemoteHostClosedError, op, request, fakeAm(account)) : nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(250);
        const auto [unused, path] = newSource(content);
        ::close(unused);
        // POST takes 0..100, the first PATCH 100..200, the second 200..250 and completes the upload on the server: the reply is lost
        auto outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
        auto row = store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin"));
        QVERIFY(row);
        QCOMPARE(row->offset, 200);

        // another write to the name, then the same content again (same size, mtime, checksum)
        auto *info = fakeAm(account)->currentRemoteState().find(QStringLiteral("big.bin"));
        QVERIFY(info);
        info->contentSize = 5;
        info->fileSize = 5;
        info->contentChar = 'z';
        server.takeVerbs();
        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
        QCOMPARE(server.takeVerbs(), QStringList({QStringLiteral("HEAD")}));
        QVERIFY(outcome.checksum.isEmpty());
        QVERIFY(outcome.etag.isEmpty());
        QCOMPARE(fakeAm(account)->currentRemoteState().find(QStringLiteral("big.bin"))->contentSize, 5);
        QVERIFY(!store->upload(QStringLiteral("space"), QStringLiteral("parent"), QStringLiteral("big.bin")));

        // the next call sends the content again
        outcome = uploadFile(manager, account, QStringLiteral("big.bin"), path);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(server.takeVerbs().first(), QStringLiteral("POST"));
        QCOMPARE(server.dataOf(QStringLiteral("big.bin")), content);
        QCOMPARE(fakeAm(account)->currentRemoteState().find(QStringLiteral("big.bin"))->contentSize, 250);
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

    // The fuzz loses only replies that FakeTus hands to lostReply, at once. Seed 10 under load: a lost reply armed for the
    // SpacesManager's GET after a credential refresh (the FakeAM answers it) fell on the next reply FakeTus answered, the
    // refusal of a resumed PATCH; the manager saw a dropped connection and rightly kept the row the model had marked refused.
    void testTusFuzzLosesOnlyRepliesFakeTusAnswers()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        setTusCapabilities(account, 100);
        FakeTus server(account);
        bool dropPatch = true;
        server.hook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request) -> QNetworkReply * {
            if (verb == "PATCH" && std::exchange(dropPatch, false)) {
                return failWith(QNetworkReply::RemoteHostClosedError, op, request, fakeAm(account));
            }
            return nullptr;
        };
        // the requests FakeTus handed to lostReply, by their index in seen
        QList<qsizetype> handed;
        server.lostReply = [&](const QByteArray &, QNetworkAccessManager::Operation, const QNetworkRequest &) -> QNetworkReply * {
            handed.append(server.seen.size() - 1);
            return nullptr;
        };
        auto store = openStore();
        TransferManager manager;
        manager.setResumeStore(store.get(), QStringLiteral("space"));
        const QByteArray content = pseudoRandom(250);
        const auto [unused, path] = newSource(content);
        ::close(unused);

        // POST, a dropped PATCH; the resume: HEAD, PATCHes
        QCOMPARE(uploadFile(manager, account, QStringLiteral("big.bin"), path).error.code, ErrorCode::ServerUnreachable);
        QVERIFY(!uploadFile(manager, account, QStringLiteral("big.bin"), path).error);
        // a PUT: no parent, not resumable
        QVERIFY(!uploadFile(manager, account, QStringLiteral("small.bin"), path, 1700000000, std::nullopt, false, QString()).error);
        // a credential refresh: the SpacesManager GETs the drives
        Q_EMIT account->credentials()->fetched();
        const auto indexOf = [&](const QByteArray &verb) {
            const auto it = std::find_if(server.seen.cbegin(), server.seen.cend(), [&](const FakeTus::Seen &s) { return s.verb == verb; });
            return it == server.seen.cend() ? qsizetype(-1) : qsizetype(it - server.seen.cbegin());
        };
        QTRY_VERIFY(indexOf("GET") >= 0);

        for (const QByteArray &verb : {QByteArrayLiteral("POST"), QByteArrayLiteral("HEAD"), QByteArrayLiteral("PATCH"), QByteArrayLiteral("PUT")}) {
            QVERIFY2(indexOf(verb) >= 0, verb.constData());
        }
        for (qsizetype i = 0; i < server.seen.size(); ++i) {
            const QByteArray &verb = server.seen.at(i).verb;
            if (TusFuzz::losesReplyOf(verb)) {
                QVERIFY2(handed.contains(i), qPrintable(QStringLiteral("%1 #%2 was not handed to lostReply").arg(QString::fromLatin1(verb)).arg(i)));
            }
        }
        // what the FakeAM answers never reaches lostReply: a fault armed there would wait for another request's reply
        QVERIFY(!TusFuzz::losesReplyOf("GET"));
        QVERIFY(!TusFuzz::losesReplyOf("PUT"));
        QVERIFY(!handed.contains(indexOf("GET")));
        QVERIFY(!handed.contains(indexOf("PUT")));
    }

    // Seeded randomised TUS uploads against the model of TusFuzz; OC_FP_TUS_FUZZ_SEEDS (count), OC_FP_TUS_FUZZ_FIRST_SEED and
    // OC_FP_TUS_FUZZ_STEPS widen the run, e.g. OC_FP_TUS_FUZZ_SEEDS=500
    void testTusRandomised_data()
    {
        QTest::addColumn<quint32>("seed");
        QTest::addColumn<int>("profile");
        const int count = qEnvironmentVariableIsSet("OC_FP_TUS_FUZZ_SEEDS") ? qEnvironmentVariableIntValue("OC_FP_TUS_FUZZ_SEEDS") : 16;
        const int first = qEnvironmentVariableIsSet("OC_FP_TUS_FUZZ_FIRST_SEED") ? qEnvironmentVariableIntValue("OC_FP_TUS_FUZZ_FIRST_SEED") : 1;
        // the network-only profiles keep the "no cause" invariants sharp: nothing else may explain a dropped row
        const int profiles[] = {TusFuzz::All, TusFuzz::Network, TusFuzz::Network | TusFuzz::Expiry, TusFuzz::Network | TusFuzz::Refusals, TusFuzz::Network | TusFuzz::ServerState,
            TusFuzz::Network};
        for (int i = 0; i < count; ++i) {
            QTest::newRow(qPrintable(QStringLiteral("seed %1").arg(first + i))) << quint32(first + i) << profiles[i % 6];
        }
    }

    void testTusRandomised()
    {
        QFETCH(quint32, seed);
        QFETCH(int, profile);
        const int steps = qEnvironmentVariableIsSet("OC_FP_TUS_FUZZ_STEPS") ? qEnvironmentVariableIntValue("OC_FP_TUS_FUZZ_STEPS") : 160;
        TusFuzz fuzz(seed, _dir.filePath(QStringLiteral("fuzz-%1").arg(seed)), profile);
        const QString failure = fuzz.run(steps);
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
    }
};

QTEST_GUILESS_MAIN(TestTransferManager)
#include "testtransfermanager.moc"
