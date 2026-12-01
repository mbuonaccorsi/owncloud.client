// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "transfermanager.h"

#include "common/checksums.h"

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

        TransferManager manager;
        QList<std::tuple<QString, qint64, qint64>> progress;
        connect(&manager, &TransferManager::progress, this, [&](const QString &id, qint64 done, qint64 total) { progress.append({id, done, total}); });

        const auto [fd, path] = newDestination();
        QVERIFY(fd >= 0);
        Outcome outcome;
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

        TransferManager manager;
        QList<std::tuple<QString, qint64, qint64>> progress;
        connect(&manager, &TransferManager::progress, this, [&](const QString &id, qint64 done, qint64 total) { progress.append({id, done, total}); });
        const auto [fd, path] = newDestination();
        Outcome outcome;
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

        TransferManager manager;
        const auto [fd, path] = newDestination();
        Outcome outcome;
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

        TransferManager manager;
        const auto [fd, path] = newDestination();
        Outcome outcome;
        manager.download(account, account->davUrl(), QStringLiteral("f"), fd, {}, QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(outcome.size, 0);
        QCOMPARE(outcome.checksum, checksum);

        // and a wrong one for the empty body fails
        checksum = QByteArrayLiteral("SHA1:0000");
        const auto [fd2, path2] = newDestination();
        Outcome outcome2;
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
        TransferManager manager;
        const auto [fd, path] = newDestination();
        Outcome outcome;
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
        TransferManager manager;
        const auto [fd, path] = newDestination();
        Outcome outcome;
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
        TransferManager manager;
        const auto [fd, path] = newDestination();
        Outcome outcome;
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
        TransferManager manager;
        const auto [fd, path] = newDestination();
        Outcome outcome;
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
        TransferManager manager;

        // quoted or not, a matching etag downloads
        const auto [fd, path] = newDestination();
        Outcome outcome;
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), fd, QLatin1Char('"') + etag + QLatin1Char('"'), QStringLiteral("t"), recorder(outcome, fd));
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(contents(path).size(), 4);

        // a different one fails before a byte is written
        const auto [fd2, path2] = newDestination();
        Outcome outcome2;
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
        TransferManager manager;
        manager.setMaxConcurrent(1);

        const auto [fd1, path1] = newDestination();
        const auto [fd2, path2] = newDestination();
        Outcome running;
        Outcome queued;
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
        TransferManager manager;
        manager.setTimeout(1s);
        QCOMPARE(manager.timeout(), 1s);
        const auto [fd, path] = newDestination();
        Outcome outcome;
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

        TransferManager manager;
        QCOMPARE(manager.maxConcurrent(), 4);
        std::array<Outcome, 6> outcomes;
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
        TransferManager manager;

        // invalid: completes synchronously
        Outcome invalid;
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), -1, {}, QStringLiteral("t"), recorder(invalid, -1));
        QCOMPARE(invalid.calls, 1);
        QCOMPARE(invalid.error.code, ErrorCode::CannotSynchronize);

        // read-only: the write fails, the descriptor is still closed
        const auto [writeFd, path] = newDestination();
        ::close(writeFd);
        const int readFd = ::open(QFile::encodeName(path).constData(), O_RDONLY);
        QVERIFY(readFd >= 0);
        Outcome readOnly;
        manager.download(account, account->davUrl(), QStringLiteral("A/a1"), readFd, {}, QStringLiteral("t"), recorder(readOnly, readFd));
        QTRY_COMPARE(readOnly.calls, 1);
        QCOMPARE(readOnly.error.code, ErrorCode::CannotSynchronize);
        QVERIFY(readOnly.fdClosedAtCompletion);
    }

    void testCompletionMayReenter()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        TransferManager manager;
        const auto [fd1, path1] = newDestination();
        const auto [fd2, path2] = newDestination();
        Outcome second;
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
        auto manager = std::make_unique<TransferManager>();
        manager->setMaxConcurrent(1);
        const auto [fd1, path1] = newDestination();
        const auto [fd2, path2] = newDestination();
        Outcome running;
        Outcome queued;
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
