// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "transfermanager.h"

#include "remotelisting.h"

#include "common/checksums.h"
#include "creds/abstractcredentials.h"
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

private:
    QByteArray _body;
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

QByteArray checksumOf(const QByteArray &data, CheckSums::Algorithm algorithm)
{
    QBuffer buffer;
    buffer.setData(data);
    buffer.open(QIODevice::ReadOnly);
    return ComputeChecksum::computeNow(&buffer, algorithm);
}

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
        QTest::addColumn<bool>("clearQueue");
        QTest::addColumn<ErrorCode>("expected");
        // the refresh never ends: still waiting for credentials
        QTest::newRow("refresh hangs") << false << ErrorCode::NotAuthenticated;
        // the parked job was dropped without anyone telling us
        QTest::newRow("job dropped") << true << ErrorCode::ServerUnreachable;
    }

    void testWatchdog()
    {
        QFETCH(bool, clearQueue);
        QFETCH(ErrorCode, expected);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        JobQueueGuard guard(account->jobQueue());
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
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
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        if (clearQueue) {
            guard.clear();
        }
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 5000);
        QVERIFY(timer.elapsed() >= 1900);
        QCOMPARE(outcome.error.code, expected);
        QVERIFY(outcome.fdClosedAtCompletion);
        QCOMPARE(manager.runningCount(), 0);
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
};

QTEST_GUILESS_MAIN(TestTransferManager)
#include "testtransfermanager.moc"
