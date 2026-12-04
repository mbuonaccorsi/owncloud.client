// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "remotelisting.h"

#include "creds/abstractcredentials.h"
#include "jobqueue.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QtTest>

using namespace OCC;
using namespace OCC::FileProvider;
using namespace std::chrono_literals;

namespace {

struct Outcome
{
    int calls = 0;
    Error error;
    RemoteItem self;
    QList<RemoteItem> children;
};

FakeAM *fakeAm(Account *account)
{
    return static_cast<FakeAM *>(account->accessManager());
}

RemoteListingJob *startListing(Account *account, const QUrl &davUrl, const QString &relPath, PropfindJob::Depth depth, Outcome &outcome)
{
    auto job = new RemoteListingJob(account, davUrl, relPath, depth);
    QObject::connect(job, &RemoteListingJob::finished, [&outcome](const Error &error, const RemoteItem &self, const QList<RemoteItem> &children) {
        ++outcome.calls;
        outcome.error = error;
        outcome.self = self;
        outcome.children = children;
    });
    job->start();
    return job;
}

/// Lists and waits for finished(); then gives a stray second emission a chance to show up.
Outcome list(Account *account, const QUrl &davUrl, const QString &relPath, PropfindJob::Depth depth)
{
    Outcome outcome;
    startListing(account, davUrl, relPath, depth, outcome);
    if (!QTest::qWaitFor([&] { return outcome.calls > 0; }, 10s)) {
        qWarning() << "listing of" << relPath << "never finished";
    }
    QTest::qWait(20);
    return outcome;
}

const RemoteItem *childNamed(const Outcome &outcome, const QString &name)
{
    for (const auto &child : outcome.children) {
        if (child.name == name) {
            return &child;
        }
    }
    return nullptr;
}

/// A reply with a fixed status, headers and body.
class ScriptedReply : public FakeReply
{
public:
    ScriptedReply(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent, int status, const QByteArray &body,
        const QList<std::pair<QByteArray, QByteArray>> &headers, std::chrono::milliseconds delay = 0ms)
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
        QTimer::singleShot(delay, this, [this] {
            Q_EMIT metaDataChanged();
            if (bytesAvailable()) {
                Q_EMIT readyRead();
            }
            checkedFinished();
        });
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

/// Never finishes, and ignores abort().
class DeafReply : public FakeHangingReply
{
public:
    using FakeHangingReply::FakeHangingReply;
    void abort() override { }
};

ScriptedReply *multistatus(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent, const QByteArray &body,
    const QByteArray &contentType = QByteArrayLiteral("application/xml; charset=utf-8"))
{
    return new ScriptedReply(op, request, parent, 207, body, {{"Content-Type", contentType}});
}

QByteArray response(const QByteArray &href, const QByteArray &props)
{
    return "<d:response><d:href>" + href + "</d:href><d:propstat><d:prop>" + props
        + "</d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>";
}

QByteArray multistatusBody(const QByteArray &responses)
{
    return "<?xml version=\"1.0\" encoding=\"utf-8\"?><d:multistatus xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\">" + responses
        + "</d:multistatus>";
}

}

class TestRemoteListing : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testDepthOneParsesSelfAndChildren()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        auto &remote = fakeAm(account)->currentRemoteState();
        remote.setModTime(QStringLiteral("A/a1"), QDateTime::fromSecsSinceEpoch(1700000000, QTimeZone::UTC));

        const auto outcome = list(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One);
        QCOMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));

        // the self entry is kept, with its id and etag
        const FileInfo *dirA = remote.find(QStringLiteral("A"));
        QCOMPARE(outcome.self.id, QString::fromUtf8(dirA->fileId));
        QCOMPARE(outcome.self.etag, QString::fromUtf8(dirA->etag));
        QCOMPARE(outcome.self.name, QStringLiteral("A"));
        QVERIFY(outcome.self.isDir);
        QCOMPARE(outcome.self.size, 0);

        QCOMPARE(outcome.children.size(), 2);
        const auto a1 = childNamed(outcome, QStringLiteral("a1"));
        QVERIFY(a1);
        const FileInfo *fileA1 = remote.find(QStringLiteral("A/a1"));
        QCOMPARE(a1->id, QString::fromUtf8(fileA1->fileId));
        QCOMPARE(a1->etag, QString::fromUtf8(fileA1->etag));
        QVERIFY(!a1->isDir);
        QCOMPARE(a1->size, 4);
        QCOMPARE(a1->mtime, 1700000000);
        QVERIFY(!a1->shared);
        QCOMPARE(a1->perms, RemotePermissions::fromServerString(QStringLiteral("RDNVCKW")));
        QVERIFY(childNamed(outcome, QStringLiteral("a2")));
    }

    void testRootAndSharedEntries()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();

        const auto outcome = list(account, account->davUrl(), QString(), PropfindJob::Depth::One);
        QCOMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        // the base URL itself: no name
        QCOMPARE(outcome.self.name, QString());
        QCOMPARE(outcome.self.id, QString::fromUtf8(fakeAm(account)->currentRemoteState().fileId));
        QCOMPARE(outcome.children.size(), 4);
        const auto s = childNamed(outcome, QStringLiteral("S"));
        QVERIFY(s);
        QVERIFY(s->isDir);
        QVERIFY(s->shared);
        QVERIFY(!childNamed(outcome, QStringLiteral("A"))->shared);
    }

    void testDepthZero()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        QByteArray depthHeader;
        QByteArray body;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation, const QNetworkRequest &request, QIODevice *device) -> QNetworkReply * {
            depthHeader = request.rawHeader("Depth");
            body = device ? device->peek(device->size()) : QByteArray();
            return nullptr;
        });

        // leading and trailing slashes are tolerated
        const auto outcome = list(account, account->davUrl(), QStringLiteral("/B/b1/"), PropfindJob::Depth::Zero);
        QCOMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(depthHeader, QByteArrayLiteral("0"));
        QCOMPARE(outcome.self.name, QStringLiteral("b1"));
        QCOMPARE(outcome.self.id, QString::fromUtf8(fakeAm(account)->currentRemoteState().find(QStringLiteral("B/b1"))->fileId));
        QCOMPARE(outcome.self.size, 16);
        QVERIFY(outcome.children.isEmpty());

        // the property set of discoveryphase.cpp
        for (const auto &property : {"<d:resourcetype/>", "<d:getlastmodified/>", "<d:getcontentlength/>", "<d:getetag/>",
                 "<id xmlns=\"http://owncloud.org/ns\"/>", "<permissions xmlns=\"http://owncloud.org/ns\"/>",
                 "<checksums xmlns=\"http://owncloud.org/ns\"/>", "<share-types xmlns=\"http://owncloud.org/ns\"/>",
                 "<downloadURL xmlns=\"http://owncloud.org/ns\"/>", "<dDC xmlns=\"http://owncloud.org/ns\"/>"}) {
            QVERIFY2(body.contains(property), property);
        }
    }

    void testSpaceHrefPrefixIsStripped()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        // a Space WebDAV URL: hrefs carry the full, percent-encoded server path
        const QUrl spaceUrl(QStringLiteral("http://localhost/dav/spaces/storage%24space"));
        QUrl requested;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            requested = request.url();
            const QByteArray prefix = "/dav/spaces/storage%24space/Docs";
            return multistatus(op, request, fakeAm(account),
                multistatusBody(response(prefix + "/", "<d:resourcetype><d:collection/></d:resourcetype><d:getetag>\"dir-etag\"</d:getetag><oc:id>dir-id</oc:id>")
                    + response(prefix + "/with%20space.txt",
                        "<d:resourcetype/><d:getetag>\"f-etag\"</d:getetag><oc:id>f-id</oc:id><d:getcontentlength>12</d:getcontentlength>"
                        "<oc:checksums><oc:checksum>ADLER32:1 SHA1:abc MD5:def</oc:checksum></oc:checksums>"
                        "<oc:permissions>RDNVW</oc:permissions><oc:share-types><oc:share-type>0</oc:share-type></oc:share-types>"
                        "<d:getlastmodified>Tue, 14 Nov 2023 22:13:20 GMT</d:getlastmodified>")
                    + response(prefix + "/sub/", "<d:resourcetype><d:collection/></d:resourcetype><oc:id>sub-id</oc:id><d:getcontentlength>99</d:getcontentlength>")
                    // without an oc:id: skipped
                    + response(prefix + "/no-id", "<d:resourcetype/>")));
        });

        const auto outcome = list(account, spaceUrl, QStringLiteral("Docs"), PropfindJob::Depth::One);
        QCOMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(requested.path(), QStringLiteral("/dav/spaces/storage$space/Docs"));
        QCOMPARE(outcome.self.name, QStringLiteral("Docs"));
        QCOMPARE(outcome.self.id, QStringLiteral("dir-id"));
        QCOMPARE(outcome.self.etag, QStringLiteral("dir-etag"));
        QCOMPARE(outcome.children.size(), 2);

        const auto file = childNamed(outcome, QStringLiteral("with space.txt"));
        QVERIFY(file);
        QCOMPARE(file->id, QStringLiteral("f-id"));
        QCOMPARE(file->etag, QStringLiteral("f-etag"));
        QCOMPARE(file->size, 12);
        QCOMPARE(file->checksumHeader, QByteArrayLiteral("SHA1:abc"));
        QCOMPARE(file->mtime, 1700000000);
        QVERIFY(file->shared);
        QVERIFY(file->perms.hasPermission(RemotePermissions::IsShared));
        QVERIFY(file->perms.hasPermission(RemotePermissions::CanWrite));

        const auto sub = childNamed(outcome, QStringLiteral("sub"));
        QVERIFY(sub);
        QVERIFY(sub->isDir);
        QCOMPARE(sub->size, 0);
    }

    void testSpaceRootSelfEntry()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        const QUrl spaceUrl(QStringLiteral("http://localhost/dav/spaces/space-id/"));
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return multistatus(op, request, fakeAm(account),
                multistatusBody(response("/dav/spaces/space-id/", "<d:resourcetype><d:collection/></d:resourcetype><d:getetag>\"root-etag\"</d:getetag><oc:id>root-id</oc:id>")
                    + response("/dav/spaces/space-id/a", "<d:resourcetype/><oc:id>a-id</oc:id>")));
        });

        const auto outcome = list(account, spaceUrl, QString(), PropfindJob::Depth::One);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(outcome.self.id, QStringLiteral("root-id"));
        QCOMPARE(outcome.self.etag, QStringLiteral("root-etag"));
        QCOMPARE(outcome.self.name, QString());
        QCOMPARE(outcome.children.size(), 1);
        QCOMPARE(outcome.children.first().name, QStringLiteral("a"));
    }

    void test404()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        const auto outcome = list(account, account->davUrl(), QStringLiteral("missing"), PropfindJob::Depth::One);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::NoSuchItem);
        QVERIFY(outcome.self.id.isEmpty());
        QVERIFY(outcome.children.isEmpty());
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
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        fakeAm(account)->errorPaths().insert(QStringLiteral("A"), status);
        const auto outcome = list(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, expected);
    }

    void testServerUnreachable()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            auto reply = new FakeErrorReply(op, request, fakeAm(account), 0);
            reply->setAttribute(QNetworkRequest::HttpStatusCodeAttribute, QVariant());
            reply->setError(QNetworkReply::ConnectionRefusedError, QStringLiteral("Connection refused"));
            return reply;
        });
        const auto outcome = list(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
    }

    void test207Errors_data()
    {
        QTest::addColumn<QByteArray>("body");
        QTest::addColumn<QByteArray>("contentType");
        const QByteArray xml = "application/xml; charset=utf-8";
        QTest::newRow("wrong content type") << multistatusBody(response("/owncloud/remote.php/dav/files/admin/A", "<oc:id>x</oc:id>"))
                                            << QByteArrayLiteral("text/html");
        QTest::newRow("broken xml") << QByteArrayLiteral("<d:multistatus xmlns:d=\"DAV:\"><d:response><d:href>") << xml;
        QTest::newRow("not a multistatus") << QByteArrayLiteral("<?xml version=\"1.0\"?><html/>") << xml;
        QTest::newRow("no response") << multistatusBody({}) << xml;
        QTest::newRow("self without id") << multistatusBody(response("/owncloud/remote.php/dav/files/admin/A", "<d:resourcetype/>")) << xml;
        QTest::newRow("foreign href") << multistatusBody(response("/elsewhere/A", "<oc:id>x</oc:id>")) << xml;
    }

    void test207Errors()
    {
        QFETCH(QByteArray, body);
        QFETCH(QByteArray, contentType);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return multistatus(op, request, fakeAm(account), body, contentType);
        });
        const auto outcome = list(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::CannotSynchronize);
        QVERIFY(!outcome.error.message.isEmpty());
        QVERIFY(outcome.children.isEmpty());
    }

    void testAbort()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new FakeHangingReply(op, request, fakeAm(account));
        });
        Outcome outcome;
        QPointer<RemoteListingJob> job = startListing(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One, outcome);
        QTest::qWait(20);
        QCOMPARE(outcome.calls, 0);
        job->abort();
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::Cancelled);
        job->abort();
        QTRY_VERIFY(!job);
        QCOMPARE(outcome.calls, 1);
    }

    void testNeverSynchronous()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        Outcome outcome;
        // no account: still asynchronous
        startListing(nullptr, accountState->account()->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One, outcome);
        QCOMPARE(outcome.calls, 0);
        QTRY_COMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
    }

    // review round 1, defect 1: an aborted listing parked for a credential refresh is not retried
    void testAbortWhileParkedForCredentials()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        JobQueueGuard guard(account->jobQueue());
        int propfinds = 0;
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (++propfinds == 1) {
                guard.block();
                return new FakeErrorReply(op, request, fakeAm(account), 401);
            }
            return nullptr;
        });
        Outcome outcome;
        QPointer<RemoteListingJob> job = startListing(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One, outcome);
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        QCOMPARE(outcome.calls, 0);
        job->abort();
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::Cancelled);
        guard.unblock();
        QTest::qWait(100);
        QCOMPARE(propfinds, 1);
        QCOMPARE(outcome.calls, 1);
        QVERIFY(!job);
    }

    // review round 1, defect 3; round 2: the code depends on whether the account was signed out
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
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            Q_EMIT credentials->authenticationStarted();
            return new FakeErrorReply(op, request, fakeAm(account), 401);
        });
        Outcome outcome;
        startListing(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One, outcome);
        QTRY_COMPARE(account->jobQueue()->size(), size_t(1));
        if (signedOut) {
            // as Credentials::finishFailedRefresh: forgets the credentials, then fails
            static_cast<FakeCredentials *>(credentials)->setReady(false);
        }
        Q_EMIT credentials->authenticationFailed();
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, expected);
        QTest::qWait(50);
        QCOMPARE(outcome.calls, 1);
    }

    // review round 2, 1: a failed refresh attempt for some other request leaves a running listing alone
    void testRunningListingSurvivesFailedRefresh()
    {
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return new ScriptedReply(op, request, fakeAm(account), 207,
                multistatusBody(response("/owncloud/remote.php/dav/files/admin/A", "<d:resourcetype><d:collection/></d:resourcetype><oc:id>a-id</oc:id>")),
                {{"Content-Type", "application/xml; charset=utf-8"}}, 400ms);
        });
        Outcome outcome;
        startListing(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One, outcome);
        QTest::qWait(100);
        Q_EMIT account->credentials()->authenticationFailed();
        QCOMPARE(outcome.calls, 0);
        QTRY_COMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(outcome.self.id, QStringLiteral("a-id"));
    }

    void testWatchdog_data()
    {
        QTest::addColumn<bool>("parked");
        QTest::addColumn<ErrorCode>("expected");
        QTest::newRow("refresh hangs") << true << ErrorCode::NotAuthenticated;
        QTest::newRow("no reply") << false << ErrorCode::ServerUnreachable;
    }

    void testWatchdog()
    {
        QFETCH(bool, parked);
        QFETCH(ErrorCode, expected);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        JobQueueGuard guard(account->jobQueue());
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            if (parked) {
                guard.block();
                return new FakeErrorReply(op, request, fakeAm(account), 401);
            }
            // never answers, not even to the FakeAM's own transfer timeout
            return new DeafReply(op, request, fakeAm(account));
        });
        auto job = new RemoteListingJob(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One);
        job->setTimeout(1s);
        QCOMPARE(job->timeout(), 1s);
        Outcome outcome;
        connect(job, &RemoteListingJob::finished, this, [&outcome](const Error &error, const RemoteItem &, const QList<RemoteItem> &) {
            ++outcome.calls;
            outcome.error = error;
        });
        QElapsedTimer timer;
        timer.start();
        job->start();
        QTRY_COMPARE_WITH_TIMEOUT(outcome.calls, 1, 5000);
        QVERIFY(timer.elapsed() >= 1900);
        QCOMPARE(outcome.error.code, expected);
        QTest::qWait(50);
        QCOMPARE(outcome.calls, 1);
    }

    // review round 1, defect 2
    void testRedirect_data()
    {
        QTest::addColumn<bool>("withTarget");
        QTest::newRow("plain") << false;
        QTest::newRow("redirect target") << true;
    }

    void testRedirect()
    {
        QFETCH(bool, withTarget);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            auto reply = new ScriptedReply(op, request, fakeAm(account), 302, {}, {{"Location", "https://login.example.com/"}, {"Content-Length", "0"}});
            if (withTarget) {
                reply->setAttribute(QNetworkRequest::RedirectionTargetAttribute, QUrl(QStringLiteral("https://login.example.com/")));
            }
            return reply;
        });
        const auto outcome = list(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One);
        QCOMPARE(outcome.calls, 1);
        QCOMPARE(outcome.error.code, ErrorCode::ServerUnreachable);
        QVERIFY2(outcome.error.message.contains(QLatin1String("302")), qPrintable(outcome.error.message));
    }

    // review round 1, defect 4: a finished() slot deletes the listing job's parent
    void testFinishedSlotDeletesParent_data()
    {
        QTest::addColumn<QString>("how");
        QTest::newRow("success") << QStringLiteral("success");
        QTest::newRow("error") << QStringLiteral("error");
        QTest::newRow("abort") << QStringLiteral("abort");
        QTest::newRow("delete self") << QStringLiteral("delete self");
    }

    void testFinishedSlotDeletesParent()
    {
        QFETCH(QString, how);
        auto accountState = createDummyAccountWithFileSupport(FileInfo::A12_B12_C12_S12());
        auto account = accountState->account();
        if (how == QLatin1String("error")) {
            fakeAm(account)->errorPaths().insert(QStringLiteral("A"), 500);
        } else if (how == QLatin1String("abort")) {
            fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
                return new FakeHangingReply(op, request, fakeAm(account));
            });
        }
        QPointer<QObject> owner = new QObject;
        QPointer<RemoteListingJob> job = new RemoteListingJob(account, account->davUrl(), QStringLiteral("A"), PropfindJob::Depth::One, owner);
        int calls = 0;
        connect(job, &RemoteListingJob::finished, this, [&](const Error &, const RemoteItem &, const QList<RemoteItem> &) {
            ++calls;
            if (how == QLatin1String("delete self")) {
                delete job.data();
            } else {
                delete owner.data();
            }
        });
        job->start();
        if (how == QLatin1String("abort")) {
            QTest::qWait(20);
            job->abort();
        }
        QTRY_VERIFY(!job);
        QCOMPARE(calls, 1);
        QTest::qWait(50);
        QCOMPARE(calls, 1);
        delete owner.data();
    }

    // hrefs are percent-encoded on the wire: names come out decoded once, byte for byte (no Unicode normalisation)
    void testSpecialCharactersInNames()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        // the Space id itself needs encoding, and so does the directory listed
        const QUrl spaceUrl(QStringLiteral("http://localhost/dav/spaces/a%23b%25c"));
        const QByteArray prefix = "/dav/spaces/a%23b%25c/d%23ir%3Fx";

        const QString nfd = QString::fromUtf8("a\xcc\x88-nfd");      // a + combining diaeresis
        const QString nfc = QString::fromUtf8("\xc3\xa4-nfc");        // precomposed
        const QString emoji = QString::fromUtf8("\xf0\x9f\x98\x80 smile"); // outside the BMP
        struct Case
        {
            QString name;
            QByteArray href; // the last path component, as sent
        };
        const QList<Case> cases = {
            {nfd, "a%CC%88-nfd"},
            {nfc, "%C3%A4-nfc"},
            {emoji, "%F0%9F%98%80%20smile"},
            {QStringLiteral("hash#tag"), "hash%23tag"},
            {QStringLiteral("100%"), "100%25"},
            {QStringLiteral("what?"), "what%3F"},
            {QStringLiteral("a+b"), "a%2Bb"},
            {QStringLiteral("plus+literal"), "plus+literal"},
            {QStringLiteral("%41"), "%2541"},
            {QStringLiteral("a b&c=d;e"), "a%20b&amp;c=d;e"},
            {QStringLiteral("semi:colon@host"), "semi:colon@host"},
            {QStringLiteral("back\\slash"), "back%5Cslash"},
        };
        QByteArray responses = response(prefix + "/", "<d:resourcetype><d:collection/></d:resourcetype><oc:id>self</oc:id>");
        for (int i = 0; i < cases.size(); ++i) {
            responses += response(prefix + "/" + cases[i].href, "<d:resourcetype/><oc:id>id" + QByteArray::number(i) + "</oc:id>");
        }
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return multistatus(op, request, fakeAm(account), multistatusBody(responses));
        });

        const auto outcome = list(account, spaceUrl, QStringLiteral("d#ir?x"), PropfindJob::Depth::One);
        QCOMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(outcome.self.name, QStringLiteral("d#ir?x"));
        QCOMPARE(outcome.children.size(), cases.size());
        for (int i = 0; i < cases.size(); ++i) {
            // in order, one item per href, and the name exactly as the server's byte sequence decodes
            QCOMPARE(outcome.children[i].id, QStringLiteral("id%1").arg(i));
            QCOMPARE(outcome.children[i].name.toUtf8().toHex(), cases[i].name.toUtf8().toHex());
        }
        // NFD and NFC stay two different names
        QVERIFY(outcome.children[0].name != outcome.children[1].name);
    }

    // a few thousand children: all kept, in order, in reasonable time
    void testLargeListing()
    {
        auto accountState = createDummyAccountWithFileSupport({});
        auto account = accountState->account();
        constexpr int count = 5000;
        const QByteArray prefix = "/owncloud/remote.php/dav/files/admin/big";
        QByteArray responses = response(prefix + "/", "<d:resourcetype><d:collection/></d:resourcetype><oc:id>self</oc:id>");
        for (int i = 0; i < count; ++i) {
            const QByteArray n = QByteArray::number(i);
            responses += response(prefix + "/file%20" + n,
                "<d:resourcetype/><d:getetag>\"e" + n + "\"</d:getetag><oc:id>id" + n + "</oc:id><d:getcontentlength>" + n
                    + "</d:getcontentlength><oc:permissions>RDNVW</oc:permissions>"
                      "<d:getlastmodified>Tue, 14 Nov 2023 22:13:20 GMT</d:getlastmodified>");
        }
        fakeAm(account)->setOverride([&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
            return multistatus(op, request, fakeAm(account), multistatusBody(responses));
        });

        QElapsedTimer timer;
        timer.start();
        Outcome outcome;
        startListing(account, account->davUrl(), QStringLiteral("big"), PropfindJob::Depth::One, outcome);
        QVERIFY(QTest::qWaitFor([&] { return outcome.calls > 0; }, 30s));
        const auto elapsed = timer.elapsed();
        qInfo() << "listing of" << count << "children took" << elapsed << "ms";
        QCOMPARE(outcome.calls, 1);
        QVERIFY2(!outcome.error, qPrintable(outcome.error.message));
        QCOMPARE(outcome.children.size(), count);
        for (int i = 0; i < count; ++i) {
            const auto &child = outcome.children[i];
            QCOMPARE(child.name, QStringLiteral("file %1").arg(i));
            QCOMPARE(child.id, QStringLiteral("id%1").arg(i));
            QCOMPARE(child.etag, QStringLiteral("e%1").arg(i));
            QCOMPARE(child.size, i);
        }
        // generous: an order of magnitude over what this takes, to catch quadratic behaviour only
        QVERIFY2(elapsed < 20000, qPrintable(QString::number(elapsed)));
    }

    void testErrorForFailedRequest()
    {
        const auto code = [](QNetworkReply::NetworkError error, int status, bool timedOut = false) {
            return errorForFailedRequest(error, status, timedOut, QStringLiteral("msg")).code;
        };
        QCOMPARE(code(QNetworkReply::OperationCanceledError, 0, true), ErrorCode::ServerUnreachable);
        QCOMPARE(code(QNetworkReply::AuthenticationRequiredError, 401), ErrorCode::NotAuthenticated);
        QCOMPARE(code(QNetworkReply::AuthenticationRequiredError, 0), ErrorCode::NotAuthenticated);
        QCOMPARE(code(QNetworkReply::ContentNotFoundError, 404), ErrorCode::NoSuchItem);
        QCOMPARE(code(QNetworkReply::ContentGoneError, 410), ErrorCode::NoSuchItem);
        QCOMPARE(code(QNetworkReply::ContentAccessDenied, 403), ErrorCode::NotPermitted);
        QCOMPARE(code(QNetworkReply::UnknownContentError, 412), ErrorCode::VersionConflict);
        QCOMPARE(code(QNetworkReply::UnknownServerError, 507), ErrorCode::InsufficientQuota);
        QCOMPARE(code(QNetworkReply::ServiceUnavailableError, 503), ErrorCode::ServerUnreachable);
        QCOMPARE(code(QNetworkReply::InternalServerError, 500), ErrorCode::CannotSynchronize);
        QCOMPARE(code(QNetworkReply::HostNotFoundError, 0), ErrorCode::ServerUnreachable);
        QCOMPARE(code(QNetworkReply::SslHandshakeFailedError, 0), ErrorCode::ServerUnreachable);
        QCOMPARE(code(QNetworkReply::ProxyConnectionRefusedError, 0), ErrorCode::ServerUnreachable);
        QCOMPARE(code(QNetworkReply::ProtocolFailure, 0), ErrorCode::CannotSynchronize);
        QCOMPARE(errorForFailedRequest(QNetworkReply::ContentNotFoundError, 404, false, QStringLiteral("msg")).message, QStringLiteral("msg"));
    }
};

QTEST_GUILESS_MAIN(TestRemoteListing)
#include "testremotelisting.moc"
