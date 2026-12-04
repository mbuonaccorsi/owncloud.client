/*
 *    This software is in the public domain, furnished "as is", without technical
 *    support, and with no warranty, express or implied, as to its usefulness for
 *    any purpose.
 *
 */

#include "common/syncjournaldb.h"
#include "jobqueue.h"
#include "syncengine.h"
#include "tusuploadjob.h"
#include "uploaddevice.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QtTest>

using namespace OCC;
using namespace std::chrono_literals;

namespace {

QVariantMap tusCapabilities(quint64 maxChunkSize)
{
    auto caps = TestUtils::testCapabilities();
    caps[QStringLiteral("files")] = QVariantMap{{QStringLiteral("tus_support"),
        QVariantMap{{QStringLiteral("version"), QStringLiteral("1.0.0")}, {QStringLiteral("resumable"), QStringLiteral("1.0.0")},
            {QStringLiteral("extension"), QStringLiteral("creation,creation-with-upload")}, {QStringLiteral("max_chunk_size"), maxChunkSize}}}};
    return caps;
}

QByteArray verbOf(QNetworkAccessManager::Operation op, const QNetworkRequest &request)
{
    switch (op) {
    case QNetworkAccessManager::HeadOperation:
        return QByteArrayLiteral("HEAD");
    case QNetworkAccessManager::GetOperation:
        return QByteArrayLiteral("GET");
    case QNetworkAccessManager::PutOperation:
        return QByteArrayLiteral("PUT");
    case QNetworkAccessManager::PostOperation:
        return QByteArrayLiteral("POST");
    case QNetworkAccessManager::DeleteOperation:
        return QByteArrayLiteral("DELETE");
    default:
        return request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
    }
}

/**
 * A TUS server (creation-with-upload, PATCH, HEAD) on top of the fake remote tree. Uploads live at
 * <account url>/tus/<n>; a finished upload becomes a file in the remote tree, as FakePutReply does.
 * Every request it sees, TUS or not, goes to the log in a canonical form for golden comparisons.
 */
class FakeTusServer
{
public:
    struct Upload
    {
        QString path;
        qint64 length = 0;
        qint64 mtime = 0;
        QByteArray checksum;
        QByteArray data;
    };

    FakeTusServer(FileInfo &remoteRoot, const QUrl &accountUrl, const QUrl &davUrl)
        : _remoteRoot(remoteRoot)
        , _accountUrl(accountUrl)
        , _davUrl(davUrl)
    {
    }

    /// Return the reply for a TUS request, or nullptr to let FakeAM handle it.
    QNetworkReply *handle(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *body, QObject *parent)
    {
        const QByteArray verb = verbOf(op, request);
        // read the body here: the request log records its size, and the server keeps it
        const QByteArray payload = body ? body->readAll() : QByteArray();
        log.append(canonical(verb, request, payload));
        if (requestHook) {
            if (auto *reply = requestHook(verb, op, request, parent)) {
                return reply;
            }
        }

        if (verb == "POST" && request.url() == _davUrl) {
            return filtered(verb, op, request, create(op, request, payload, parent), parent);
        }
        if (verb != "HEAD" && verb != "PATCH") {
            return nullptr;
        }
        const QString location = request.url().toString();
        if (!_uploads.contains(location)) {
            return new FakeErrorReply(op, request, parent, 404);
        }
        if (verb == "HEAD") {
            auto *reply = new FakePayloadReply(op, request, {}, parent);
            reply->setRawHeader("Upload-Offset", QByteArray::number(_uploads[location].data.size()));
            reply->setRawHeader("Upload-Length", QByteArray::number(_uploads[location].length));
            reply->setRawHeader("Tus-Resumable", "1.0.0");
            return reply;
        }
        if (patchOverride) {
            if (auto *reply = patchOverride(op, request, parent)) {
                return reply;
            }
        }
        Upload &upload = _uploads[location];
        if (request.rawHeader("Upload-Offset").toLongLong() != upload.data.size()) {
            ++offsetMismatches;
            return new FakeErrorReply(op, request, parent, 409);
        }
        return filtered(verb, op, request, accept(op, request, upload, payload, parent, 204), parent);
    }

    /// The requests seen so far, canonical, with the given values replaced by names.
    QStringList takeLog(const QMap<QString, QString> &names = {})
    {
        QStringList out;
        for (QString line : std::as_const(log)) {
            for (auto it = names.cbegin(); it != names.cend(); ++it) {
                line.replace(it.key(), it.value());
            }
            out.append(line);
        }
        log.clear();
        return out;
    }

    const QMap<QString, Upload> &uploads() const { return _uploads; }

    QStringList log;
    /// Accept at most this many bytes of each request body (a server reporting a short offset).
    qint64 acceptLimit = -1;
    /// Leave the etag out of the reply that completes an upload.
    bool omitEtagOnCompletion = false;
    /// Consulted for PATCH requests to a known upload; return a reply to replace the server's.
    std::function<QNetworkReply *(QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *)> patchOverride;
    /// Consulted for every request after it is logged; return a reply to replace the server's.
    std::function<QNetworkReply *(const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *)> requestHook;

    /// Consulted for the replies to POST and PATCH after the server applied them; return a reply to replace the real one (a reply that is lost on the way).
    std::function<QNetworkReply *(const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *)> lostReply;
    /// The number of PATCH requests refused because their Upload-Offset wasn't what the server holds.
    int offsetMismatches = 0;

    /// The server forgets the upload (expired, cleaned up).
    void forget(const QString &location) { _uploads.remove(location); }
    /// The server loses the bytes of an upload beyond @p size.
    void truncate(const QString &location, qint64 size) { _uploads[location].data.truncate(size); }

    /// The server receives the rest of an upload by other means (a reply that never arrived).
    void completeUpload(const QString &location, const QByteArray &rest)
    {
        Upload &upload = _uploads[location];
        upload.data.append(rest);
        Q_ASSERT(upload.data.size() == upload.length);
        finish(upload);
    }

private:
    QNetworkReply *filtered(const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request, QNetworkReply *real, QObject *parent)
    {
        if (lostReply) {
            if (auto *replacement = lostReply(verb, op, request, parent)) {
                delete real;
                return replacement;
            }
        }
        return real;
    }

    QString canonical(const QByteArray &verb, const QNetworkRequest &request, const QByteArray &payload) const
    {
        QString url = request.url().toString();
        url.replace(_accountUrl.toString(), QStringLiteral("<account>"));
        QStringList headers;
        for (const auto &rawName : request.rawHeaderList()) {
            // Qt reports header names in lower case, or as set, depending on the version
            const QByteArray name = rawName.toLower();
            if (name == "x-request-id") {
                continue;
            }
            QString value = QString::fromUtf8(request.rawHeader(name));
            if (name == "upload-metadata") {
                QStringList decoded;
                for (const auto &pair : request.rawHeader(name).split(',')) {
                    const auto parts = pair.split(' ');
                    decoded.append(QString::fromUtf8(parts.value(0)) + QLatin1Char(':') + QString::fromUtf8(QByteArray::fromBase64(parts.value(1))));
                }
                value = decoded.join(QLatin1Char(','));
            }
            headers.append(QString::fromUtf8(name) + QLatin1Char('=') + value);
        }
        headers.sort();
        return QStringLiteral("%1 %2 [%3] body=%4").arg(QString::fromUtf8(verb), url, headers.join(QStringLiteral("; ")), QString::number(payload.size()));
    }

    QNetworkReply *create(QNetworkAccessManager::Operation op, const QNetworkRequest &request, const QByteArray &payload, QObject *parent)
    {
        Upload upload;
        for (const auto &pair : request.rawHeader("Upload-Metadata").split(',')) {
            const auto parts = pair.split(' ');
            const QByteArray value = QByteArray::fromBase64(parts.value(1));
            if (parts.value(0) == "filename") {
                upload.path = QString::fromUtf8(value);
            } else if (parts.value(0) == "mtime") {
                upload.mtime = value.toLongLong();
            } else if (parts.value(0) == "checksum") {
                upload.checksum = value;
            }
        }
        upload.length = request.rawHeader("Upload-Length").toLongLong();
        const QString location = _accountUrl.toString() + QStringLiteral("/tus/%1").arg(++_lastId);
        auto &stored = _uploads[location];
        stored = upload;
        auto *reply = accept(op, request, stored, payload, parent, 201);
        reply->setRawHeader("Location", location.toUtf8());
        return reply;
    }

    FakePayloadReply *accept(
        QNetworkAccessManager::Operation op, const QNetworkRequest &request, Upload &upload, const QByteArray &payload, QObject *parent, int status)
    {
        upload.data.append(acceptLimit >= 0 ? payload.left(acceptLimit) : payload);
        auto *reply = new FakePayloadReply(op, request, {}, parent);
        reply->setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        // the fake replies report no upload progress of their own; FakePayloadReply answers after 10 ms
        QTimer::singleShot(0, reply, [reply, sent = payload.size()] { Q_EMIT reply->uploadProgress(sent, sent); });
        reply->setRawHeader("Tus-Resumable", "1.0.0");
        reply->setRawHeader("Upload-Offset", QByteArray::number(upload.data.size()));
        if (upload.data.size() == upload.length) {
            const FileInfo *file = finish(upload);
            if (!omitEtagOnCompletion) {
                reply->setRawHeader("OC-ETag", '"' + file->etag + '"');
            }
            reply->setRawHeader("OC-FileID", file->fileId);
            reply->setRawHeader("OC-Perm", "RDNVW");
        }
        return reply;
    }

    /// A finished upload becomes a file in the remote tree.
    FileInfo *finish(const Upload &upload)
    {
        const QString path = upload.path.mid(upload.path.startsWith(QLatin1Char('/')) ? 1 : 0);
        FileInfo *file = _remoteRoot.find(path);
        const char contentChar = upload.data.isEmpty() ? 'W' : upload.data.at(0);
        if (file) {
            file->contentSize = upload.length;
            file->contentChar = contentChar;
        } else {
            file = _remoteRoot.create(path, upload.length, contentChar);
        }
        file->fileSize = file->contentSize;
        file->setLastModifiedFromSecondsUTC(upload.mtime);
        _remoteRoot.find(path, /*invalidateEtags=*/true);
        return file;
    }

    FileInfo &_remoteRoot;
    QUrl _accountUrl;
    QUrl _davUrl;
    QMap<QString, Upload> _uploads;
    int _lastId = 0;
};

const QDateTime fixedMtime = QDateTime::fromSecsSinceEpoch(1700000000, QTimeZone::UTC);

}

class TestTusUploadJob : public QObject
{
    Q_OBJECT

    /// A fake folder whose server speaks TUS with the given chunk limit; synced once unless asked not to.
    std::unique_ptr<FakeFolder> tusFolder(quint64 maxChunkSize, std::unique_ptr<FakeTusServer> &server, bool sync = true)
    {
        auto folder = std::make_unique<FakeFolder>(FileInfo::A12_B12_C12_S12());
        folder->account()->setCapabilities({folder->account()->url(), tusCapabilities(maxChunkSize)});
        server = std::make_unique<FakeTusServer>(folder->remoteModifier(), folder->account()->url(), folder->account()->davUrl());
        auto *srv = server.get();
        folder->setServerOverride([srv, am = folder->account()->accessManager()](QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                      QIODevice *body) { return srv->handle(op, request, body, am); });
        if (sync && !folder->syncOnce()) {
            return nullptr;
        }
        server->log.clear();
        return folder;
    }

    /// What a job's device factory was asked for, and the devices it handed out.
    struct Devices
    {
        QList<QPair<qint64, qint64>> requested;
        QList<QPointer<QIODevice>> handedOut;
        /// Fail the request with this number (0-based) instead of handing out a device.
        int failAt = -1;

        bool anyOpen() const
        {
            return std::any_of(handedOut.cbegin(), handedOut.cend(), [](const QPointer<QIODevice> &device) { return device && device->isOpen(); });
        }
    };

    /// A job uploading @p content as "A/new" (metadata filename "/A/new").
    static TusUploadJob *makeJob(FakeFolder &folder, const QByteArray &content, QObject *parent, const std::shared_ptr<Devices> &devices = {})
    {
        auto factory = [content, devices](qint64 offset, qint64 size, QString *error) -> std::unique_ptr<QIODevice> {
            if (devices && devices->requested.size() == devices->failAt) {
                devices->requested.append({offset, size});
                *error = QStringLiteral("no device");
                return nullptr;
            }
            auto device = std::make_unique<QBuffer>();
            device->setData(content.mid(offset, size));
            device->open(QIODevice::ReadOnly);
            if (devices) {
                devices->requested.append({offset, size});
                devices->handedOut.append(device.get());
            }
            return device;
        };
        auto *job =
            new TusUploadJob(folder.account(), folder.account()->davUrl(), QStringLiteral("/A/new"), factory, content.size(), 1700000000, "SHA1:abc", parent);
        job->setHeaders({{"X-OC-Mtime", "1700000000"}});
        return job;
    }

    static QStringList chunks(const Devices &devices)
    {
        QStringList out;
        for (const auto &[offset, size] : devices.requested) {
            out.append(QStringLiteral("%1+%2").arg(offset).arg(size));
        }
        return out;
    }

    static QNetworkReply *dropConnection(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent)
    {
        auto *reply = new FakeErrorReply(op, request, parent, 0);
        reply->setError(QNetworkReply::RemoteHostClosedError, QStringLiteral("dropped"));
        return reply;
    }

    static QStringList offsets(const QSignalSpy &spy)
    {
        QStringList out;
        for (const auto &args : spy) {
            out.append(QString::number(args.at(0).toLongLong()));
        }
        return out;
    }

    // the requests of a ten-byte upload as "A/tus" in chunks of four bytes, as PropagateUploadFileTUS sends them
    const QString goldenDiscovery = QStringLiteral("PROPFIND <account>/remote.php/dav/files/admin/ [depth=1; prefer=return=minimal] body=467");
    const QString goldenPost = QStringLiteral(
        "POST <account>/remote.php/dav/files/admin/ [content-length=4; content-type=application/offset+octet-stream; tus-resumable=1.0.0; "
        "upload-length=10; upload-metadata=filename:/A/tus,checksum:DUMMY_FOR_TESTS 0x1,mtime:1700000000; upload-offset=0; x-oc-mtime=1700000000] body=4");
    const QString goldenPatch4 =
        QStringLiteral("PATCH <account>/tus/1 [content-length=4; content-type=application/offset+octet-stream; tus-resumable=1.0.0; upload-offset=4; "
                       "x-oc-mtime=1700000000] body=4");
    const QString goldenPatch8 =
        QStringLiteral("PATCH <account>/tus/1 [content-length=2; content-type=application/offset+octet-stream; tus-resumable=1.0.0; upload-offset=8; "
                       "x-oc-mtime=1700000000] body=2");

    /// The journal holds what the server reported for @p path.
    static void verifyRecord(FakeFolder &fakeFolder, const QString &path)
    {
        SyncJournalFileRecord record;
        QVERIFY(fakeFolder.syncJournal()->getFileRecord(path, record));
        const FileInfo *remote = fakeFolder.currentRemoteState().find(path);
        QVERIFY(remote);
        QCOMPARE(record._etag, remote->etag);
        QCOMPARE(record._fileId, remote->fileId);
        QVERIFY(!record._remotePerm.isNull());
    }


    // ---- helpers of the tests below

    static QByteArray randomBytes(qsizetype size, quint32 seed = 7)
    {
        QRandomGenerator generator(seed);
        QByteArray bytes(size, Qt::Uninitialized);
        for (qsizetype i = 0; i < size; ++i) {
            bytes[i] = static_cast<char>(generator.bounded(256));
        }
        return bytes;
    }

    /// Write @p content to the local file, with the mtime the golden tests use.
    static void writeLocal(FakeFolder &fakeFolder, const QString &path, const QByteArray &content)
    {
        QFile file(fakeFolder.localPath() + path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(content), content.size());
        QVERIFY(file.flush());
        QVERIFY(file.setFileTime(fixedMtime, QFileDevice::FileModificationTime));
        file.close();
    }

    /// A sync that can't hang the test: false if the engine did not finish in time.
    static bool syncWithin(FakeFolder &fakeFolder, bool *succeeded, std::chrono::milliseconds timeout = 20s)
    {
        QSignalSpy spy(fakeFolder.syncEngine(), &SyncEngine::finished);
        fakeFolder.scheduleSync();
        if (!spy.wait(timeout)) {
            return false;
        }
        *succeeded = spy.first().first().toBool();
        return true;
    }

    static qint64 bodyOf(const QString &line) { return line.mid(line.lastIndexOf(QLatin1String("body=")) + 5).toLongLong(); }

    static QString verbOfLine(const QString &line) { return line.left(line.indexOf(QLatin1Char(' '))); }

    /// The log lines of the TUS requests (everything but the discovery PROPFINDs).
    static QStringList tusLines(const QStringList &log)
    {
        QStringList out;
        for (const auto &line : log) {
            if (!line.startsWith(QLatin1String("PROPFIND"))) {
                out.append(line);
            }
        }
        return out;
    }

    static QString headerOf(const QString &line, const QString &name)
    {
        const int start = line.indexOf(QLatin1Char('[')) + 1;
        const QStringList headers = line.mid(start, line.indexOf(QLatin1Char(']')) - start).split(QLatin1String("; "));
        for (const auto &header : headers) {
            if (header.startsWith(name + QLatin1Char('='))) {
                return header.mid(name.size() + 1);
            }
        }
        return {};
    }

    /// The bytes of the upload for @p path that is complete, or the longest one.
    static QByteArray serverData(const FakeTusServer &server, const QString &path)
    {
        QByteArray best;
        for (const auto &upload : server.uploads()) {
            if (upload.path == path && upload.data.size() >= best.size()) {
                best = upload.data;
            }
        }
        return best;
    }

    /// No upload holds anything but the prefix of @p content, and none more than its length.
    static bool onlyPrefixesOf(const FakeTusServer &server, const QByteArray &content)
    {
        for (const auto &upload : server.uploads()) {
            if (upload.data.size() > upload.length || upload.data != content.left(upload.data.size())) {
                return false;
            }
        }
        return true;
    }

    static QNetworkReply *failWith(
        QNetworkReply::NetworkError error, QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent, int httpStatus = 0)
    {
        auto *reply = new FakeErrorReply(op, request, parent, httpStatus);
        reply->setError(error, QStringLiteral("injected"));
        return reply;
    }

    /// Seeded faults for a server: dropped connections, timeouts, 503, short offsets, and replies lost after the server applied the request.
    static void injectFaults(FakeTusServer &server, const std::shared_ptr<QRandomGenerator> &rng, const std::shared_ptr<bool> &enabled, qint64 minAccepted)
    {
        server.requestHook = [rng, enabled, &server, minAccepted](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                 QObject *parent) -> QNetworkReply * {
            server.acceptLimit = -1;
            if (!*enabled) {
                return nullptr;
            }
            const quint32 roll = rng->bounded(100);
            if (roll < 12) {
                return failWith(QNetworkReply::RemoteHostClosedError, op, request, parent);
            }
            if (roll < 20) {
                return failWith(QNetworkReply::TimeoutError, op, request, parent);
            }
            if (roll < 28) {
                return failWith(QNetworkReply::InternalServerError, op, request, parent, 503);
            }
            if (roll < 40 && verb != "HEAD") {
                server.acceptLimit = minAccepted + rng->bounded(5);
            }
            return nullptr;
        };
        server.lostReply = [rng, enabled](
                               const QByteArray &, QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            if (!*enabled) {
                return nullptr;
            }
            const quint32 roll = rng->bounded(100);
            if (roll < 6) {
                return failWith(QNetworkReply::RemoteHostClosedError, op, request, parent);
            }
            if (roll < 12) {
                return failWith(QNetworkReply::TimeoutError, op, request, parent);
            }
            return nullptr;
        };
    }

private Q_SLOTS:
    /*
     * Golden requests of PropagateUploadFileTUS. The expected lines were recorded from the
     * implementation before the TUS sequence moved into TusUploadJob, which must not change a
     * byte on the wire.
     */
    void testPropagatorGoldenNewFileChunked()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        fakeFolder->localModifier().insert(QStringLiteral("A/tus"), 10_B, 'T');
        fakeFolder->localModifier().setModTime(QStringLiteral("A/tus"), fixedMtime);
        QVERIFY(fakeFolder->applyLocalModificationsAndSync());
        QCOMPARE(fakeFolder->currentLocalState(), fakeFolder->currentRemoteState());
        QCOMPARE(server->takeLog(), (QStringList{goldenDiscovery, goldenPost, goldenPatch4, goldenPatch8}));
        verifyRecord(*fakeFolder, QStringLiteral("A/tus"));
        QVERIFY(!fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);
    }

    void testPropagatorGoldenModifiedFile()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(0, server);
        QVERIFY(fakeFolder);
        const QString etag = QString::fromUtf8(fakeFolder->remoteModifier().find(QStringLiteral("A/a1"))->etag);
        fakeFolder->localModifier().setContents(QStringLiteral("A/a1"), 5_B, 'M');
        fakeFolder->localModifier().setModTime(QStringLiteral("A/a1"), fixedMtime);
        QVERIFY(fakeFolder->applyLocalModificationsAndSync());
        QCOMPARE(fakeFolder->currentLocalState(), fakeFolder->currentRemoteState());
        QCOMPARE(server->takeLog({{etag, QStringLiteral("<etag a1>")}}),
            (QStringList{goldenDiscovery,
                QStringLiteral("POST <account>/remote.php/dav/files/admin/ [content-length=5; content-type=application/offset+octet-stream; "
                               "if-match=\"<etag a1>\"; tus-resumable=1.0.0; upload-length=5; "
                               "upload-metadata=filename:/A/a1,checksum:DUMMY_FOR_TESTS 0x1,mtime:1700000000; upload-offset=0; "
                               "x-oc-mtime=1700000000] body=5")}));
        verifyRecord(*fakeFolder, QStringLiteral("A/a1"));
    }

    void testPropagatorGoldenResumeFromJournal()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        fakeFolder->localModifier().insert(QStringLiteral("A/tus"), 10_B, 'T');
        fakeFolder->localModifier().setModTime(QStringLiteral("A/tus"), fixedMtime);
        // the second PATCH drops the connection
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 2 ? dropConnection(op, request, parent) : nullptr;
        };
        QVERIFY(!fakeFolder->applyLocalModificationsAndSync());
        const auto info = fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"));
        QVERIFY(info._valid);
        QCOMPARE(info._url.toString(), fakeFolder->account()->url().toString() + QStringLiteral("/tus/1"));
        QCOMPARE(server->takeLog(), (QStringList{goldenDiscovery, goldenPost, goldenPatch4, goldenPatch8}));

        fakeFolder->syncJournal()->wipeErrorBlacklist();
        QVERIFY(fakeFolder->syncOnce());
        QCOMPARE(fakeFolder->currentLocalState(), fakeFolder->currentRemoteState());
        QVERIFY(!fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);
        QCOMPARE(server->takeLog(), (QStringList{goldenDiscovery, QStringLiteral("HEAD <account>/tus/1 [] body=0"), goldenPatch8}));
        verifyRecord(*fakeFolder, QStringLiteral("A/tus"));
    }

    void testPropagatorGoldenNoEtagOnCompletion()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(0, server);
        QVERIFY(fakeFolder);
        server->omitEtagOnCompletion = true;
        fakeFolder->localModifier().insert(QStringLiteral("A/tus"), 10_B, 'T');
        fakeFolder->localModifier().setModTime(QStringLiteral("A/tus"), fixedMtime);
        QVERIFY(fakeFolder->applyLocalModificationsAndSync());
        QCOMPARE(fakeFolder->currentLocalState(), fakeFolder->currentRemoteState());
        QCOMPARE(server->takeLog(),
            (QStringList{goldenDiscovery,
                QStringLiteral("POST <account>/remote.php/dav/files/admin/ [content-length=10; content-type=application/offset+octet-stream; "
                               "tus-resumable=1.0.0; upload-length=10; upload-metadata=filename:/A/tus,checksum:DUMMY_FOR_TESTS 0x1,mtime:1700000000; "
                               "upload-offset=0; x-oc-mtime=1700000000] body=10"),
                QStringLiteral("PROPFIND <account>/remote.php/dav/files/admin/A/tus [depth=0; prefer=return=minimal] body=193")}));
        SyncJournalFileRecord record;
        QVERIFY(fakeFolder->syncJournal()->getFileRecord(QStringLiteral("A/tus"), record));
        QCOMPARE(record._etag, fakeFolder->currentRemoteState().find(QStringLiteral("A/tus"))->etag);
    }

    void testPropagatorGoldenTimeout()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        fakeFolder->localModifier().insert(QStringLiteral("A/tus"), 10_B, 'T');
        fakeFolder->localModifier().setModTime(QStringLiteral("A/tus"), fixedMtime);
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            if (++patches == 1) {
                auto *reply = new FakeErrorReply(op, request, parent, 0);
                reply->setError(QNetworkReply::TimeoutError, QStringLiteral("timed out"));
                return reply;
            }
            return nullptr;
        };
        // The offset query after a timeout asks the upload URL itself, and the upload continues from
        // the offset it reports. (Before the extraction it went to the dav URL plus the upload URL's
        // path, which no server knows, and the upload failed.)
        QVERIFY(fakeFolder->applyLocalModificationsAndSync());
        QCOMPARE(fakeFolder->currentLocalState(), fakeFolder->currentRemoteState());
        QCOMPARE(server->takeLog(),
            (QStringList{
                goldenDiscovery, goldenPost, goldenPatch4, QStringLiteral("HEAD <account>/tus/1 [tus-resumable=1.0.0] body=0"), goldenPatch4, goldenPatch8}));
        verifyRecord(*fakeFolder, QStringLiteral("A/tus"));
    }

    void testPropagatorGoldenFileChangedDuringUpload()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        fakeFolder->localModifier().insert(QStringLiteral("A/tus"), 10_B, 'T');
        fakeFolder->localModifier().setModTime(QStringLiteral("A/tus"), fixedMtime);
        // the file grows while the first PATCH is on the way: the upload stops after it
        const QString localFile = fakeFolder->localPath() + QStringLiteral("A/tus");
        server->patchOverride = [localFile](QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            QFile file(localFile);
            if (file.size() == 10 && file.open(QIODevice::Append)) {
                file.write("more");
            }
            return nullptr;
        };
        // a message, not an error: the next sync picks the file up again
        QVERIFY(fakeFolder->applyLocalModificationsAndSync());
        QCOMPARE(server->takeLog(), (QStringList{goldenDiscovery, goldenPost, goldenPatch4}));
        QTest::qWait(50);
        QVERIFY(server->log.isEmpty());
        QCOMPARE(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._url.toString(),
            fakeFolder->account()->url().toString() + QStringLiteral("/tus/1"));
    }

    void testPropagatorResumeOfACompleteUploadOpensNothing()
    {
#ifdef Q_OS_WIN
        QSKIP("QFile::setPermissions can't make a file unreadable on Windows");
#endif
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        fakeFolder->localModifier().insert(QStringLiteral("A/tus"), 10_B, 'T');
        fakeFolder->localModifier().setModTime(QStringLiteral("A/tus"), fixedMtime);
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 2 ? dropConnection(op, request, parent) : nullptr;
        };
        QVERIFY(!fakeFolder->applyLocalModificationsAndSync());
        server->takeLog();

        // The last chunk did arrive, only the reply was lost; and the file can't be read (a
        // stand-in for a file another program holds locked). The resume HEAD reports the upload
        // complete, so the file is never opened and the upload succeeds.
        const QString location = fakeFolder->account()->url().toString() + QStringLiteral("/tus/1");
        server->requestHook = [&](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            if (verb == "HEAD") {
                server->completeUpload(location, QByteArray(2, 'T'));
            }
            return nullptr;
        };
        // The file becomes unreadable at the first progress report of the upload: after the
        // checksum, which must read it (so not before the sync), and before doStartUpload could
        // open it ahead of the HEAD.
        const QString localFile = fakeFolder->localPath() + QStringLiteral("A/tus");
        bool madeUnreadable = false;
        connect(fakeFolder->syncEngine(), &SyncEngine::transmissionProgress, this, [&](const ProgressInfo &progress) {
            if (!madeUnreadable && progress._currentItems.contains(QStringLiteral("A/tus"))) {
                madeUnreadable = QFile::setPermissions(localFile, {});
            }
        });
        fakeFolder->syncJournal()->wipeErrorBlacklist();
        const bool synced = fakeFolder->syncOnce();
        QVERIFY(madeUnreadable);
        QFile::setPermissions(localFile, QFile::ReadOwner | QFile::WriteOwner);
        QVERIFY(synced);
        QCOMPARE(server->takeLog(),
            (QStringList{goldenDiscovery, QStringLiteral("HEAD <account>/tus/1 [] body=0"),
                QStringLiteral("PROPFIND <account>/remote.php/dav/files/admin/A/tus [depth=0; prefer=return=minimal] body=193")}));
        QCOMPARE(fakeFolder->currentLocalState(), fakeFolder->currentRemoteState());
    }

    void testPropagatorOpensTheFilePerChunk()
    {
#ifdef Q_OS_WIN
        QSKIP("QFile::setPermissions can't make a file unreadable on Windows");
#endif
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        fakeFolder->localModifier().insert(QStringLiteral("A/tus"), 10_B, 'T');
        fakeFolder->localModifier().setModTime(QStringLiteral("A/tus"), fixedMtime);
        // the file becomes unreadable once the first chunk is sent: the second one can't be had
        const QString localFile = fakeFolder->localPath() + QStringLiteral("A/tus");
        server->requestHook = [localFile](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            if (verb == "POST") {
                QFile::setPermissions(localFile, {});
            }
            return nullptr;
        };
        ItemCompletedSpy completeSpy(*fakeFolder);
        const bool synced = fakeFolder->applyLocalModificationsAndSync();
        QFile::setPermissions(localFile, QFile::ReadOwner | QFile::WriteOwner);
        QVERIFY(!synced);
        QCOMPARE(server->takeLog(), (QStringList{goldenDiscovery, goldenPost}));
        const auto item = completeSpy.findItem(QStringLiteral("A/tus"));
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::SoftError);
        QVERIFY(!item->_errorString.isEmpty());
    }

    // the error mapping of PropagateUploadCommon::commonErrorHandling, reached through TUS
    void testPropagatorInsufficientStorage()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        fakeFolder->localModifier().insert(QStringLiteral("A/tus"), 10_B, 'T');
        server->requestHook = [](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                  QObject *parent) -> QNetworkReply * { return verb == "POST" ? new FakeErrorReply(op, request, parent, 507) : nullptr; };
        ItemCompletedSpy completeSpy(*fakeFolder);
        QVERIFY(!fakeFolder->applyLocalModificationsAndSync());
        const auto item = completeSpy.findItem(QStringLiteral("A/tus"));
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::DetailError);
        QCOMPARE(item->_httpErrorCode, 507);
        QVERIFY(item->_errorString.contains(QLatin1String("exceeds the quota")));
    }

    void testPropagatorPreconditionFailed()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        fakeFolder->localModifier().insert(QStringLiteral("A/tus"), 10_B, 'T');
        server->patchOverride = [](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return new FakeErrorReply(op, request, parent, 412);
        };
        ItemCompletedSpy completeSpy(*fakeFolder);
        QVERIFY(!fakeFolder->applyLocalModificationsAndSync());
        const auto item = completeSpy.findItem(QStringLiteral("A/tus"));
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::SoftError);
        QCOMPARE(item->_httpErrorCode, 412);
        QVERIFY(fakeFolder->syncEngine()->isAnotherSyncNeeded());
        // the parent is discovered again, and the error counts towards resetting the upload
        SyncJournalFileRecord parent;
        QVERIFY(fakeFolder->syncJournal()->getFileRecord(QStringLiteral("A"), parent));
        QCOMPARE(parent._etag, QByteArrayLiteral("_invalid_"));
        QCOMPARE(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._errorCount, 1);
    }

    void testPropagatorPatchConflict()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        fakeFolder->localModifier().insert(QStringLiteral("A/tus"), 10_B, 'T');
        server->patchOverride = [](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return new FakeErrorReply(op, request, parent, 409);
        };
        ItemCompletedSpy completeSpy(*fakeFolder);
        QVERIFY(!fakeFolder->applyLocalModificationsAndSync());
        const auto item = completeSpy.findItem(QStringLiteral("A/tus"));
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::NormalError);
        QCOMPARE(item->_httpErrorCode, 409);
        QVERIFY(!item->_errorString.isEmpty());
        // the upload stays resumable
        QCOMPARE(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._url.toString(),
            fakeFolder->account()->url().toString() + QStringLiteral("/tus/1"));
    }

    void testPropagatorQueueClearedMidUpload()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        // the queue blocks when the creation is on its way, and is cleared as a sign-out would: the queued chunk is dropped
        server->requestHook = [&](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            if (verb == "POST") {
                guard.block();
                QTimer::singleShot(50, fakeFolder->syncEngine(), [&guard] { guard.clear(); });
            }
            return nullptr;
        };
        ItemCompletedSpy completeSpy(*fakeFolder);
        bool ok = true;
        QVERIFY(syncWithin(*fakeFolder, &ok, 5s));
        QVERIFY(!ok);
        const auto item = completeSpy.findItem(QStringLiteral("A/tus"));
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::SoftError);
        QCOMPARE(item->_errorString, QStringLiteral("The request was cancelled"));
        QCOMPARE(tusLines(server->takeLog()).size(), 1);
        // the upload can be continued
        QVERIFY(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);
        server->requestHook = nullptr;
        fakeFolder->syncJournal()->wipeErrorBlacklist();
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QCOMPARE(server->uploads().size(), 1);
    }

    void testPropagatorAbortWhileQueued()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        server->requestHook = [&](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            if (verb == "POST") {
                guard.block();
                QTimer::singleShot(50, fakeFolder->syncEngine(), [&] { fakeFolder->syncEngine()->abort(QStringLiteral("test")); });
                QTimer::singleShot(150, fakeFolder->syncEngine(), [&guard] { guard.unblock(); });
            }
            return nullptr;
        };
        bool ok = true;
        QVERIFY(syncWithin(*fakeFolder, &ok, 5s));
        QVERIFY(!ok);
        // the queue unblocks after the abort: the dropped chunk is never sent
        QTest::qWait(300);
        QCOMPARE(tusLines(server->takeLog()).size(), 1);
        QVERIFY(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);
    }

    void testPropagatorInvalidOffsetStartsAFreshUpload()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 2 ? dropConnection(op, request, parent) : nullptr;
        };
        bool ok = true;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        QVERIFY(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);
        server->takeLog();

        // the resume HEAD reports more than the file holds
        server->requestHook = [](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                  QObject *parent) -> QNetworkReply * {
            if (verb != "HEAD") {
                return nullptr;
            }
            auto *reply = new FakePayloadReply(op, request, {}, parent);
            reply->setRawHeader("Upload-Offset", "99");
            reply->setRawHeader("Tus-Resumable", "1.0.0");
            return reply;
        };
        ItemCompletedSpy completeSpy(*fakeFolder);
        fakeFolder->syncJournal()->wipeErrorBlacklist();
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        const auto item = completeSpy.findItem(QStringLiteral("A/tus"));
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::SoftError);
        QVERIFY(item->_errorString.contains(QLatin1String("99")));
        QCOMPARE(tusLines(server->takeLog()), QStringList{QStringLiteral("HEAD <account>/tus/1 [] body=0")});
        // the stored upload is gone
        QVERIFY(!fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);

        // so the next sync creates a new one and completes it
        server->requestHook = nullptr;
        server->patchOverride = nullptr;
        fakeFolder->syncJournal()->wipeErrorBlacklist();
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        const QStringList requests = tusLines(server->takeLog());
        QCOMPARE(requests.size(), 3);
        QCOMPARE(verbOfLine(requests.first()), QStringLiteral("POST"));
        QCOMPARE(server->uploads().size(), 2);
        QCOMPARE(server->uploads().last().data, content);
        QCOMPARE(fakeFolder->currentLocalState(), fakeFolder->currentRemoteState());
    }

    void testCreateAndChunkedUpload()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = QByteArrayLiteral("0123456789");
        auto *job = makeJob(*fakeFolder, content, fakeFolder.get());
        QSignalSpy started(job, &TusUploadJob::requestStarted);
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        QSignalSpy progress(job, &TusUploadJob::progress);
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());

        QCOMPARE(job->error(), QNetworkReply::NoError);
        QCOMPARE(offsets(confirmed), (QStringList{QStringLiteral("4"), QStringLiteral("8"), QStringLiteral("10")}));
        QCOMPARE(started.count(), 3);
        QCOMPARE(job->offset(), qint64(10));
        QCOMPARE(job->uploadUrl().toString(), fakeFolder->account()->url().toString() + QStringLiteral("/tus/1"));
        QCOMPARE(job->httpStatusCode(), 204);

        const FileInfo *file = fakeFolder->currentRemoteState().find(QStringLiteral("A/new"));
        QVERIFY(file);
        QCOMPARE(server->uploads().first().data, content);
        QCOMPARE(file->lastModifiedInSecondsUTC(), qint64(1700000000));
        QCOMPARE(job->etag(), QString::fromUtf8(file->etag));
        QCOMPARE(job->fileId(), file->fileId);

        // progress per chunk: offset plus the bytes sent, of the total
        QVERIFY(!progress.isEmpty());
        QCOMPARE(progress.last().at(0).toLongLong(), qint64(10));
        QCOMPARE(progress.last().at(1).toLongLong(), qint64(10));

        QCOMPARE(server->takeLog(),
            (QStringList{QStringLiteral("POST <account>/remote.php/dav/files/admin/ [content-length=4; content-type=application/offset+octet-stream; "
                                        "tus-resumable=1.0.0; upload-length=10; upload-metadata=filename:/A/new,checksum:SHA1 abc,mtime:1700000000; "
                                        "upload-offset=0; x-oc-mtime=1700000000] body=4"),
                QStringLiteral("PATCH <account>/tus/1 [content-length=4; content-type=application/offset+octet-stream; tus-resumable=1.0.0; "
                               "upload-offset=4; x-oc-mtime=1700000000] body=4"),
                QStringLiteral("PATCH <account>/tus/1 [content-length=2; content-type=application/offset+octet-stream; tus-resumable=1.0.0; "
                               "upload-offset=8; x-oc-mtime=1700000000] body=2")}));
    }

    void testSingleRequestWithoutChunkLimit()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(0, server, false);
        QVERIFY(fakeFolder);
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get());
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(job->error(), QNetworkReply::NoError);
        QCOMPARE(job->httpStatusCode(), 201);
        const auto log = server->takeLog();
        QCOMPARE(log.size(), 1);
        QVERIFY(log.first().startsWith(QLatin1String("POST ")));
        QVERIFY(log.first().endsWith(QLatin1String("body=10")));
    }

    void testEmptyFile()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        auto *job = makeJob(*fakeFolder, QByteArray(), fakeFolder.get());
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(job->error(), QNetworkReply::NoError);
        QCOMPARE(job->offset(), qint64(0));
        const auto log = server->takeLog();
        QCOMPARE(log.size(), 1);
        QVERIFY(log.first().startsWith(QLatin1String("POST ")));
        QVERIFY(log.first().contains(QLatin1String("upload-length=0")));
        QVERIFY(log.first().endsWith(QLatin1String("body=0")));
        QVERIFY(fakeFolder->currentRemoteState().find(QStringLiteral("A/new")));
    }

    void testDevicePerChunk()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get(), devices);
        // no device is open when the job reports anything
        QList<bool> openAtSignal;
        connect(job, &TusUploadJob::offsetConfirmed, this, [&] { openAtSignal.append(devices->anyOpen()); });
        connect(job, &TusUploadJob::finished, this, [&] { openAtSignal.append(devices->anyOpen()); });
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(job->error(), QNetworkReply::NoError);
        QCOMPARE(chunks(*devices), (QStringList{QStringLiteral("0+4"), QStringLiteral("4+4"), QStringLiteral("8+2")}));
        QCOMPARE(devices->handedOut.size(), 3);
        QCOMPARE(openAtSignal, (QList<bool>{false, false, false, false}));
    }

    void testDeviceClosedBeforeAnError()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        server->patchOverride = [](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return new FakeErrorReply(op, request, parent, 409);
        };
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get(), devices);
        bool openAtFinished = true;
        connect(job, &TusUploadJob::finished, this, [&] { openAtFinished = devices->anyOpen(); });
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(job->httpStatusCode(), 409);
        QCOMPARE(devices->handedOut.size(), 2);
        QVERIFY(!openAtFinished);
    }

    void testResumeHeadOpensNothing()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = QByteArrayLiteral("0123456789");
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 1 ? dropConnection(op, request, parent) : nullptr;
        };
        auto *first = makeJob(*fakeFolder, content, fakeFolder.get());
        QSignalSpy firstFinished(first, &TusUploadJob::finished);
        first->start();
        QVERIFY(firstFinished.wait());
        const QUrl uploadUrl = first->uploadUrl();

        // partly uploaded: the HEAD opens nothing, the chunks after it do
        auto devices = std::make_shared<Devices>();
        qsizetype requestedAtHead = -1;
        server->requestHook = [&](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            if (verb == "HEAD") {
                requestedAtHead = devices->requested.size();
            }
            return nullptr;
        };
        auto *second = makeJob(*fakeFolder, content, fakeFolder.get(), devices);
        second->setResumeUrl(uploadUrl);
        QSignalSpy secondFinished(second, &TusUploadJob::finished);
        second->start();
        QVERIFY(secondFinished.wait());
        QCOMPARE(second->error(), QNetworkReply::NoError);
        QCOMPARE(requestedAtHead, 0);
        QCOMPARE(chunks(*devices), (QStringList{QStringLiteral("4+4"), QStringLiteral("8+2")}));

        // complete on the server: nothing is opened at all
        auto none = std::make_shared<Devices>();
        auto *third = makeJob(*fakeFolder, content, fakeFolder.get(), none);
        third->setResumeUrl(uploadUrl);
        QSignalSpy thirdFinished(third, &TusUploadJob::finished);
        third->start();
        QVERIFY(thirdFinished.wait());
        QCOMPARE(third->error(), QNetworkReply::NoError);
        QCOMPARE(third->offset(), qint64(10));
        QVERIFY(none->requested.isEmpty());
    }

    void testDeviceFactoryFailure()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        auto devices = std::make_shared<Devices>();
        devices->failAt = 1;
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get(), devices);
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(finished.count(), 1);
        QCOMPARE(job->error(), QNetworkReply::UnknownContentError);
        QCOMPARE(job->errorString(), QStringLiteral("no device"));
        QVERIFY(!job->lastRequest());
        QCOMPARE(job->offset(), qint64(4));
        QCOMPARE(chunks(*devices), (QStringList{QStringLiteral("0+4"), QStringLiteral("4+4")}));
        const auto log = server->takeLog();
        QCOMPARE(log.size(), 1);
        QVERIFY(log.first().startsWith(QLatin1String("POST ")));
    }

    void testResumeAfterDroppedPatch()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = QByteArrayLiteral("0123456789");
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 1 ? dropConnection(op, request, parent) : nullptr;
        };

        auto *first = makeJob(*fakeFolder, content, fakeFolder.get());
        QSignalSpy firstFinished(first, &TusUploadJob::finished);
        first->start();
        QVERIFY(firstFinished.wait());
        QCOMPARE(firstFinished.count(), 1);
        QCOMPARE(first->error(), QNetworkReply::RemoteHostClosedError);
        QVERIFY(first->lastRequest());
        QCOMPARE(first->offset(), qint64(4));
        const QUrl uploadUrl = first->uploadUrl();
        QCOMPARE(uploadUrl.toString(), fakeFolder->account()->url().toString() + QStringLiteral("/tus/1"));
        server->takeLog();

        // a new job, as after a restart: the stored URL, the offset from the server
        auto *second = makeJob(*fakeFolder, content, fakeFolder.get());
        second->setResumeUrl(uploadUrl);
        QSignalSpy confirmed(second, &TusUploadJob::offsetConfirmed);
        QSignalSpy secondFinished(second, &TusUploadJob::finished);
        second->start();
        QVERIFY(secondFinished.wait());
        QCOMPARE(second->error(), QNetworkReply::NoError);
        QCOMPARE(offsets(confirmed), (QStringList{QStringLiteral("4"), QStringLiteral("8"), QStringLiteral("10")}));
        QCOMPARE(second->uploadUrl(), uploadUrl);
        QCOMPARE(server->uploads().size(), 1);
        QCOMPARE(server->uploads().first().data, content);
        QVERIFY(fakeFolder->currentRemoteState().find(QStringLiteral("A/new")));
        QCOMPARE(server->takeLog(),
            (QStringList{QStringLiteral("HEAD <account>/tus/1 [] body=0"),
                QStringLiteral("PATCH <account>/tus/1 [content-length=4; content-type=application/offset+octet-stream; tus-resumable=1.0.0; "
                               "upload-offset=4; x-oc-mtime=1700000000] body=4"),
                QStringLiteral("PATCH <account>/tus/1 [content-length=2; content-type=application/offset+octet-stream; tus-resumable=1.0.0; "
                               "upload-offset=8; x-oc-mtime=1700000000] body=2")}));
    }

    void testTimeoutQueriesTheUploadUrl()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = QByteArrayLiteral("0123456789");
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            if (++patches == 1) {
                auto *reply = new FakeErrorReply(op, request, parent, 0);
                reply->setError(QNetworkReply::TimeoutError, QStringLiteral("timed out"));
                return reply;
            }
            return nullptr;
        };
        auto *job = makeJob(*fakeFolder, content, fakeFolder.get());
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(finished.count(), 1);
        QCOMPARE(job->error(), QNetworkReply::NoError);
        // POST, the timed-out PATCH, the HEAD's offset, then the remaining chunks
        QCOMPARE(offsets(confirmed), (QStringList{QStringLiteral("4"), QStringLiteral("4"), QStringLiteral("8"), QStringLiteral("10")}));
        QCOMPARE(server->uploads().first().data, content);
        const auto log = server->takeLog();
        QCOMPARE(log.size(), 5);
        QCOMPARE(log.at(2), QStringLiteral("HEAD <account>/tus/1 [tus-resumable=1.0.0] body=0"));
        QCOMPARE(job->uploadUrl().toString(), fakeFolder->account()->url().toString() + QStringLiteral("/tus/1"));
        QVERIFY(log.at(3).startsWith(QLatin1String("PATCH <account>/tus/1 ")) && log.at(3).contains(QLatin1String("upload-offset=4")));
        QVERIFY(log.at(4).contains(QLatin1String("upload-offset=8")));
    }

    void testResumeOfAnUploadTheServerHoldsNothingOf()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(0, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = QByteArrayLiteral("0123456789");
        // the creation POST carried no bytes the server kept
        server->acceptLimit = 0;
        auto *first = makeJob(*fakeFolder, content, fakeFolder.get());
        connect(first, &TusUploadJob::offsetConfirmed, first, &TusUploadJob::abort);
        first->start();
        QTRY_COMPARE(server->log.size(), 1);
        QTRY_VERIFY(!first->uploadUrl().isEmpty());
        QCOMPARE(first->offset(), qint64(0));
        server->acceptLimit = -1;
        server->takeLog();

        auto *second = makeJob(*fakeFolder, content, fakeFolder.get());
        second->setResumeUrl(first->uploadUrl());
        QSignalSpy finished(second, &TusUploadJob::finished);
        second->start();
        QVERIFY(finished.wait());
        QCOMPARE(second->error(), QNetworkReply::NoError);
        QCOMPARE(server->uploads().first().data, content);
        const auto log = server->takeLog();
        QCOMPARE(log.size(), 2);
        QVERIFY(log.at(1).startsWith(QLatin1String("PATCH <account>/tus/1 ")));
        QVERIFY(log.at(1).contains(QLatin1String("upload-offset=0")));
    }

    void testServerReportsShorterOffset()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(0, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = QByteArrayLiteral("0123456789");
        server->acceptLimit = 3;
        auto *job = makeJob(*fakeFolder, content, fakeFolder.get());
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(job->error(), QNetworkReply::NoError);
        // each request continues from what the server holds, not from what was sent
        QCOMPARE(offsets(confirmed), (QStringList{QStringLiteral("3"), QStringLiteral("6"), QStringLiteral("9"), QStringLiteral("10")}));
        QCOMPARE(server->uploads().first().data, content);
        const auto log = server->takeLog();
        QCOMPARE(log.size(), 4);
        QVERIFY(log.at(1).contains(QLatin1String("upload-offset=3")) && log.at(1).endsWith(QLatin1String("body=7")));
        QVERIFY(log.at(3).contains(QLatin1String("upload-offset=9")) && log.at(3).endsWith(QLatin1String("body=1")));
    }

    void testOffsetConflict()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        server->patchOverride = [](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return new FakeErrorReply(op, request, parent, 409);
        };
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get());
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(finished.count(), 1);
        QVERIFY(job->error() != QNetworkReply::NoError);
        QCOMPARE(job->httpStatusCode(), 409);
        QVERIFY(!job->errorString().isEmpty());
        // the last offset the server confirmed, to resume from
        QCOMPARE(job->offset(), qint64(4));
        QVERIFY(job->etag().isEmpty());
    }

    void testAbort()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        QPointer<QNetworkReply> hanging;
        server->patchOverride = [&hanging](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            hanging = new FakeHangingReply(op, request, parent);
            return hanging;
        };
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get());
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QTRY_VERIFY(hanging);
        job->abort();
        QVERIFY(hanging->isFinished());
        QCOMPARE(hanging->error(), QNetworkReply::OperationCanceledError);
        QTest::qWait(50);
        QCOMPARE(finished.count(), 0);
        QCOMPARE(server->log.size(), 2);
    }

    void testAbortBetweenChunks()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get());
        connect(job, &TusUploadJob::offsetConfirmed, job, &TusUploadJob::abort);
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QTRY_COMPARE(confirmed.count(), 1);
        QTest::qWait(50);
        QCOMPARE(finished.count(), 0);
        QCOMPARE(server->log.size(), 1);
        QCOMPARE(job->offset(), qint64(4));
    }

    void testRequestCancelledFromOutside()
    {
        // what PropagateUploadCommon::abortNetworkJobs does with the requests it tracks
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        bool patchSeen = false;
        server->patchOverride = [&patchSeen](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            patchSeen = true;
            return new FakeHangingReply(op, request, parent);
        };
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get());
        QPointer<AbstractNetworkJob> request;
        connect(job, &TusUploadJob::requestStarted, this, [&request](AbstractNetworkJob *started) { request = started; });
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QTRY_VERIFY(patchSeen);
        QVERIFY(request);
        request->abort();
        QTRY_COMPARE(finished.count(), 1);
        QCOMPARE(job->error(), QNetworkReply::OperationCanceledError);
    }

    void testAbortWhileQueued()
    {
        // a request that waits in a blocked JobQueue was never sent, so it doesn't own its body yet
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        guard.block();
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get(), devices);
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QCOMPARE(devices->handedOut.size(), 1);
        QVERIFY(devices->handedOut.first());
        job->abort();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!devices->handedOut.first());
        guard.unblock();
        QTest::qWait(20);
        QVERIFY(server->log.isEmpty());
        QCOMPARE(finished.count(), 0);
    }

    void testDeletingAQueuedJob()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        guard.block();
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get(), devices);
        job->start();
        QVERIFY(devices->handedOut.first());
        delete job;
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!devices->handedOut.first());
        guard.unblock();
        QTest::qWait(20);
        QVERIFY(server->log.isEmpty());
    }

    void testAbortedQueuedRequestIsNeverSent()
    {
        // what PropagateUploadCommon::abortNetworkJobs does to a request that waits in a blocked queue,
        // with the queue unblocking before the aborted request is deleted
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        guard.block();
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get());
        QPointer<AbstractNetworkJob> request;
        connect(job, &TusUploadJob::requestStarted, this, [&request](AbstractNetworkJob *started) { request = started; });
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(request);
        QVERIFY(!request->hasReply());
        request->abort();
        QVERIFY(request->aborted());
        guard.unblock();
        QTRY_COMPARE(finished.count(), 1);
        QCOMPARE(job->error(), QNetworkReply::OperationCanceledError);
        QTest::qWait(20);
        QVERIFY(server->log.isEmpty());
    }

    void testQueueDropsTheRequest()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        guard.block();
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get(), devices);
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        // what a sign-out does: the queued request is aborted, which deletes it without a finish
        QVERIFY(guard.clear());
        QTRY_COMPARE(finished.count(), 1);
        QCOMPARE(job->error(), QNetworkReply::OperationCanceledError);
        QVERIFY(!job->errorString().isEmpty());
        QVERIFY(!job->lastRequest());
        QVERIFY(!devices->handedOut.first());
        QVERIFY(server->log.isEmpty());
    }

    void testDeletingARunningJob()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        QPointer<QNetworkReply> hanging;
        server->patchOverride = [&hanging](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            hanging = new FakeHangingReply(op, request, parent);
            return hanging;
        };
        auto *job = makeJob(*fakeFolder, QByteArrayLiteral("0123456789"), fakeFolder.get());
        job->start();
        QTRY_VERIFY(hanging);
        delete job;
        QVERIFY(!hanging || hanging->isFinished());
        QTest::qWait(20);
    }

    /*
     * W4-C test-engineer additions, propagator level. Everything down to "job level" passes
     * against the propagator as it was before the extraction, except where a test says otherwise.
     */
    void testPropagatorChunkBoundaries_data()
    {
        QTest::addColumn<int>("size");
        QTest::addColumn<int>("chunk");
        // the chunk limit 0 is "no limit"
        QTest::newRow("exactly two chunks") << 8 << 4;
        QTest::newRow("exactly one chunk") << 4 << 4;
        QTest::newRow("exactly three chunks") << 12 << 4;
        QTest::newRow("one byte over a chunk") << 5 << 4;
        QTest::newRow("one byte short of two chunks") << 7 << 4;
        QTest::newRow("one byte") << 1 << 4;
        QTest::newRow("one byte, chunk of one") << 1 << 1;
        QTest::newRow("three chunks of one byte") << 3 << 1;
        QTest::newRow("smaller than the chunk") << 3 << 64;
        QTest::newRow("empty file") << 0 << 4;
        QTest::newRow("empty file without chunk limit") << 0 << 0;
        QTest::newRow("no chunk limit") << 10 << 0;
    }

    void testPropagatorChunkBoundaries()
    {
        QFETCH(int, size);
        QFETCH(int, chunk);
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(chunk, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(size);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);

        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QVERIFY(fakeFolder->currentRemoteState().find(QStringLiteral("A/tus")));
        QCOMPARE(fakeFolder->currentRemoteState().find(QStringLiteral("A/tus"))->contentSize, qint64(size));
        // POST, then PATCHes: no request is empty (but the single one of an empty file), none exceeds the limit, together they are the file
        const QStringList requests = tusLines(server->takeLog());
        QVERIFY(!requests.isEmpty());
        QCOMPARE(verbOfLine(requests.first()), QStringLiteral("POST"));
        qint64 total = 0;
        for (qsizetype i = 0; i < requests.size(); ++i) {
            QCOMPARE(verbOfLine(requests.at(i)), i == 0 ? QStringLiteral("POST") : QStringLiteral("PATCH"));
            QCOMPARE(headerOf(requests.at(i), QStringLiteral("upload-offset")).toLongLong(), total);
            const qint64 body = bodyOf(requests.at(i));
            QVERIFY2(size == 0 || body > 0, qPrintable(requests.at(i)));
            QVERIFY2(chunk == 0 || body <= chunk, qPrintable(requests.at(i)));
            total += body;
        }
        QCOMPARE(total, qint64(size));
        const qint64 expectedRequests = size == 0 ? 1 : chunk == 0 ? 1 : (size + chunk - 1) / chunk;
        QCOMPARE(qint64(requests.size()), expectedRequests);
        QVERIFY(!fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);
        verifyRecord(*fakeFolder, QStringLiteral("A/tus"));
    }

    void testPropagatorChunkSizeChangesBetweenRuns()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(12);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        // the connection drops on the third request: the server holds 8 bytes
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 2 ? dropConnection(op, request, parent) : nullptr;
        };
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content.left(8));
        server->takeLog();

        // the server raises its limit between the runs: the rest goes in the chunks of the new limit
        fakeFolder->account()->setCapabilities({fakeFolder->account()->url(), tusCapabilities(3)});
        fakeFolder->syncJournal()->wipeErrorBlacklist();
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        const QStringList requests = tusLines(server->takeLog());
        QCOMPARE(requests.size(), 3);
        QCOMPARE(verbOfLine(requests.at(0)), QStringLiteral("HEAD"));
        QCOMPARE(headerOf(requests.at(1), QStringLiteral("upload-offset")), QStringLiteral("8"));
        QCOMPARE(bodyOf(requests.at(1)), qint64(3));
        QCOMPARE(headerOf(requests.at(2), QStringLiteral("upload-offset")), QStringLiteral("11"));
        QCOMPARE(bodyOf(requests.at(2)), qint64(1));
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QCOMPARE(server->uploads().size(), 1);
        QCOMPARE(server->offsetMismatches, 0);
    }

    void testPropagatorResumeFromWhatTheServerHolds_data()
    {
        QTest::addColumn<int>("held");
        QTest::addColumn<int>("chunk");
        // the creation request carried the first @held bytes the server kept; nothing after that arrived
        QTest::newRow("1 of 10") << 1 << 4;
        QTest::newRow("4 of 10, a chunk boundary") << 4 << 4;
        QTest::newRow("9 of 10, one byte missing") << 9 << 0;
        QTest::newRow("3 of 10, one request for the rest") << 3 << 0;
    }

    void testPropagatorResumeFromWhatTheServerHolds()
    {
        QFETCH(int, held);
        QFETCH(int, chunk);
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(chunk, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        server->acceptLimit = held;
        server->patchOverride = [](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return dropConnection(op, request, parent);
        };
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content.left(held));
        QVERIFY(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);
        server->takeLog();

        server->acceptLimit = -1;
        server->patchOverride = nullptr;
        fakeFolder->syncJournal()->wipeErrorBlacklist();
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        const QStringList requests = tusLines(server->takeLog());
        QCOMPARE(verbOfLine(requests.first()), QStringLiteral("HEAD"));
        qint64 offset = held;
        for (qsizetype i = 1; i < requests.size(); ++i) {
            QCOMPARE(verbOfLine(requests.at(i)), QStringLiteral("PATCH"));
            QCOMPARE(headerOf(requests.at(i), QStringLiteral("upload-offset")).toLongLong(), offset);
            offset += bodyOf(requests.at(i));
        }
        QCOMPARE(offset, qint64(10));
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QCOMPARE(server->uploads().size(), 1);
        QCOMPARE(server->offsetMismatches, 0);
        QVERIFY(!fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);
    }

    void testPropagatorResumeWhenTheServerLostBytes()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 2 ? dropConnection(op, request, parent) : nullptr;
        };
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        // 8 bytes arrived, then the server loses the second chunk: the HEAD reports less than the first run had confirmed
        const QString location = fakeFolder->account()->url().toString() + QStringLiteral("/tus/1");
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")).size(), 8);
        server->patchOverride = nullptr;
        server->takeLog();
        server->truncate(location, 2);

        fakeFolder->syncJournal()->wipeErrorBlacklist();
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        const QStringList requests = tusLines(server->takeLog());
        QCOMPARE(requests.size(), 3);
        QCOMPARE(verbOfLine(requests.at(0)), QStringLiteral("HEAD"));
        QCOMPARE(headerOf(requests.at(1), QStringLiteral("upload-offset")), QStringLiteral("2"));
        QCOMPARE(headerOf(requests.at(2), QStringLiteral("upload-offset")), QStringLiteral("6"));
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QCOMPARE(server->offsetMismatches, 0);
    }

    void testPropagatorHeadersOnEveryRequest()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(3, server);
        QVERIFY(fakeFolder);
        const QString etag = QString::fromUtf8(fakeFolder->remoteModifier().find(QStringLiteral("A/a1"))->etag);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/a1"), content);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        const QStringList log = tusLines(server->takeLog({{etag, QStringLiteral("<etag a1>")}}));
        for (const auto &line : log) {
            const bool isPost = line.startsWith(QLatin1String("POST"));
            QVERIFY2(line.startsWith(QLatin1String("POST")) || line.startsWith(QLatin1String("PATCH")), qPrintable(line));
            QVERIFY2(headerOf(line, QStringLiteral("x-oc-mtime")) == QStringLiteral("1700000000"), qPrintable(line));
            QCOMPARE(headerOf(line, QStringLiteral("tus-resumable")), QStringLiteral("1.0.0"));
            QCOMPARE(headerOf(line, QStringLiteral("content-type")), QStringLiteral("application/offset+octet-stream"));
            QCOMPARE(headerOf(line, QStringLiteral("content-length")).toLongLong(), bodyOf(line));
            QVERIFY2(!headerOf(line, QStringLiteral("upload-offset")).isEmpty(), qPrintable(line));
            // metadata and length only create the upload
            QCOMPARE(!headerOf(line, QStringLiteral("upload-metadata")).isEmpty(), isPost);
            QCOMPARE(!headerOf(line, QStringLiteral("upload-length")).isEmpty(), isPost);
            if (isPost) {
                QVERIFY2(headerOf(line, QStringLiteral("upload-metadata")).contains(QLatin1String("mtime:1700000000")), qPrintable(line));
                QVERIFY2(headerOf(line, QStringLiteral("upload-metadata")).contains(QLatin1String("checksum:")), qPrintable(line));
            }
        }
        // 10 bytes in chunks of 3: four requests each. The modified file's every request carries its etag; the new file's none does.
        int withIfMatch = 0;
        for (const auto &line : log) {
            if (!headerOf(line, QStringLiteral("if-match")).isEmpty()) {
                QCOMPARE(headerOf(line, QStringLiteral("if-match")), QStringLiteral("\"<etag a1>\""));
                ++withIfMatch;
            }
        }
        QCOMPARE(log.size(), 8);
        QCOMPARE(withIfMatch, 4);
        QCOMPARE(serverData(*server, QStringLiteral("/A/a1")), content);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
    }

    void testPropagatorFileRemovedBetweenChunks()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), randomBytes(10));
        const QString localFile = fakeFolder->localPath() + QStringLiteral("A/tus");
        server->requestHook = [localFile](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            if (verb == "POST") {
                QFile::remove(localFile);
            }
            return nullptr;
        };
        ItemCompletedSpy completeSpy(*fakeFolder);
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        const auto item = completeSpy.findItem(QStringLiteral("A/tus"));
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::SoftError);
        QCOMPARE(item->_errorString, QStringLiteral("The local file was removed during sync."));
        // no chunk follows the removal
        QCOMPARE(tusLines(server->takeLog()).size(), 1);
        QTest::qWait(50);
        QVERIFY(server->log.isEmpty());
    }

    void testPropagatorFileRemovedDuringTheLastChunk()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(8);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        const QString localFile = fakeFolder->localPath() + QStringLiteral("A/tus");
        int patches = 0;
        server->patchOverride = [&patches, localFile](QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            if (++patches == 1) {
                QFile::remove(localFile);
            }
            return nullptr;
        };
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        // the server has everything: the upload counts, and the next sync deals with the removal
        QVERIFY(ok);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QVERIFY(fakeFolder->syncEngine()->isAnotherSyncNeeded());
    }

    void testPropagatorFileChangedBetweenChunks()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), randomBytes(10));
        const QString localFile = fakeFolder->localPath() + QStringLiteral("A/tus");
        // only the modification time changes, as when another program saves the same content
        server->requestHook = [localFile](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            if (verb == "POST") {
                QFile file(localFile);
                if (file.open(QIODevice::ReadWrite)) {
                    file.setFileTime(fixedMtime.addSecs(60), QFileDevice::FileModificationTime);
                }
            }
            return nullptr;
        };
        ItemCompletedSpy completeSpy(*fakeFolder);
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        // a message, not an error: the file is picked up again
        QVERIFY(ok);
        const auto item = completeSpy.findItem(QStringLiteral("A/tus"));
        QVERIFY(item);
        QCOMPARE(item->_status, SyncFileItem::Message);
        QCOMPARE(item->_errorString, QStringLiteral("Local file changed during sync. It will be resumed."));
        QVERIFY(fakeFolder->syncEngine()->isAnotherSyncNeeded());
        QCOMPARE(tusLines(server->takeLog()).size(), 1);
    }

    void testPropagatorFileChangedDuringTheLastChunk()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(8);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        const QString localFile = fakeFolder->localPath() + QStringLiteral("A/tus");
        int patches = 0;
        server->patchOverride = [&patches, localFile](QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            if (++patches == 1) {
                QFile file(localFile);
                if (file.open(QIODevice::ReadWrite)) {
                    file.setFileTime(fixedMtime.addSecs(60), QFileDevice::FileModificationTime);
                }
            }
            return nullptr;
        };
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QVERIFY(fakeFolder->syncEngine()->isAnotherSyncNeeded());
    }

    void testPropagatorAbortBeforeTheFirstRequest()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        // the engine is told to stop as soon as the item is reported as started
        bool aborted = false;
        connect(fakeFolder->syncEngine(), &SyncEngine::transmissionProgress, this, [&](const ProgressInfo &progress) {
            if (!aborted && progress._currentItems.contains(QStringLiteral("A/tus"))) {
                aborted = true;
                fakeFolder->syncEngine()->abort(QStringLiteral("test"));
            }
        });
        bool ok = true;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(aborted);
        QVERIFY(!ok);
        QVERIFY(tusLines(server->takeLog()).isEmpty());
        QVERIFY(server->uploads().isEmpty());
        QTest::qWait(50);
        QVERIFY(server->log.isEmpty());
        // and the next sync does the upload
        disconnect(fakeFolder->syncEngine(), &SyncEngine::transmissionProgress, this, nullptr);
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
    }

    void testPropagatorAbortDuringTheCreation()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        QPointer<QNetworkReply> hanging;
        auto *engine = fakeFolder->syncEngine();
        server->requestHook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                  QObject *parent) -> QNetworkReply * {
            if (verb == "POST" && !hanging) {
                hanging = new FakeHangingReply(op, request, parent);
                QTimer::singleShot(20, engine, [engine] { engine->abort(QStringLiteral("test")); });
                return hanging;
            }
            return nullptr;
        };
        bool ok = true;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        QVERIFY(!hanging || hanging->isFinished());
        QCOMPARE(tusLines(server->takeLog()).size(), 1);
        QVERIFY(!fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);

        server->requestHook = nullptr;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
    }

    void testPropagatorAbortBetweenChunksResumes()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        // The engine is told to stop when the server confirmed the first 4 bytes: the first report of 4 is
        // the upload progress of the creation request, the second one the confirmed offset, right before the next chunk starts.
        bool aborted = false;
        int reportsOfFour = 0;
        connect(fakeFolder->syncEngine(), &SyncEngine::transmissionProgress, this, [&](const ProgressInfo &progress) {
            if (!aborted && progress.completedSize() >= 4 && ++reportsOfFour == 2) {
                aborted = true;
                fakeFolder->syncEngine()->abort(QStringLiteral("test"));
            }
        });
        bool ok = true;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(aborted);
        QVERIFY(!ok);
        QTest::qWait(50);
        QCOMPARE(tusLines(server->takeLog()).size(), 1);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content.left(4));
        // the creation was confirmed before the abort was seen: its URL is in the journal
        QVERIFY(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);

        disconnect(fakeFolder->syncEngine(), &SyncEngine::transmissionProgress, this, nullptr);
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        const QStringList requests = tusLines(server->takeLog());
        QCOMPARE(requests.size(), 3);
        QCOMPARE(verbOfLine(requests.at(0)), QStringLiteral("HEAD"));
        QCOMPARE(headerOf(requests.at(1), QStringLiteral("upload-offset")), QStringLiteral("4"));
        QCOMPARE(headerOf(requests.at(2), QStringLiteral("upload-offset")), QStringLiteral("8"));
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QCOMPARE(server->uploads().size(), 1);
        QCOMPARE(server->offsetMismatches, 0);
    }

    void testPropagatorAbortDuringAChunk()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        auto *engine = fakeFolder->syncEngine();
        QPointer<QNetworkReply> hanging;
        server->patchOverride = [&](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            hanging = new FakeHangingReply(op, request, parent);
            QTimer::singleShot(20, engine, [engine] { engine->abort(QStringLiteral("test")); });
            return hanging;
        };
        bool ok = true;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        QVERIFY(!hanging || hanging->isFinished());
        QCOMPARE(tusLines(server->takeLog()).size(), 2);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content.left(4));
        QVERIFY(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);

        server->patchOverride = nullptr;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QCOMPARE(server->offsetMismatches, 0);
    }

    void testPropagatorQueueBlockedAroundRequests()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        bool blockedWhileSeen = false;
        // the queue is blocked once the creation is on its way: the chunks wait, and go when it is unblocked
        server->requestHook = [&](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            if (verb == "POST") {
                guard.block();
                QTimer::singleShot(100, fakeFolder->syncEngine(), [&guard] { guard.unblock(); });
            } else if (verb == "PATCH" && fakeFolder->account()->jobQueue()->isBlocked()) {
                blockedWhileSeen = true;
            }
            return nullptr;
        };
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        QVERIFY(!blockedWhileSeen);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QCOMPARE(tusLines(server->takeLog()).size(), 3);
        QCOMPARE(server->offsetMismatches, 0);
    }

    void testPropagatorUploadGoneFromTheServer()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 1 ? dropConnection(op, request, parent) : nullptr;
        };
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        const QString location = fakeFolder->account()->url().toString() + QStringLiteral("/tus/1");
        server->forget(location);
        server->takeLog();

        // The server has forgotten the upload: the HEAD fails with 404, the item fails, and the journal keeps
        // the dead URL, so every later sync asks for it again. Only the server-announced reset codes
        // (see the next test) get out of this. Pinned as it was before the extraction.
        for (int attempt = 0; attempt < 3; ++attempt) {
            ItemCompletedSpy completeSpy(*fakeFolder);
            fakeFolder->syncJournal()->wipeErrorBlacklist();
            QVERIFY(syncWithin(*fakeFolder, &ok));
            QVERIFY(!ok);
            const auto item = completeSpy.findItem(QStringLiteral("A/tus"));
            QVERIFY(item);
            QCOMPARE(item->_httpErrorCode, 404);
            QCOMPARE(item->_status, SyncFileItem::NormalError);
            QVERIFY(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);
            const QStringList requests = tusLines(server->takeLog());
            QCOMPARE(requests.size(), 1);
            QCOMPARE(requests.first(), QStringLiteral("HEAD <account>/tus/1 [] body=0"));
        }
    }

    void testPropagatorUploadGoneFromTheServerIsResetByAnnouncedCodes()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        auto caps = tusCapabilities(4);
        caps[QStringLiteral("dav")] = QVariantMap{{QStringLiteral("httpErrorCodesThatResetFailingChunkedUploads"), QVariantList{404}}};
        fakeFolder->account()->setCapabilities({fakeFolder->account()->url(), caps});
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 1 ? dropConnection(op, request, parent) : nullptr;
        };
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        server->forget(fakeFolder->account()->url().toString() + QStringLiteral("/tus/1"));

        // the fourth failure resets the upload, the fifth sync creates it again
        int failures = 0;
        for (int attempt = 0; attempt < 8 && !ok; ++attempt) {
            fakeFolder->syncJournal()->wipeErrorBlacklist();
            QVERIFY(syncWithin(*fakeFolder, &ok));
            failures += !ok;
        }
        QVERIFY(ok);
        QCOMPARE(failures, 4);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
    }

    void testPropagatorProgressOnlyGrowsAndEndsAtTheSize()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), randomBytes(10));
        QList<qint64> completed;
        qint64 total = 0;
        connect(fakeFolder->syncEngine(), &SyncEngine::transmissionProgress, this, [&](const ProgressInfo &progress) {
            completed.append(progress.completedSize());
            total = progress.totalSize();
        });
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        QVERIFY(!completed.isEmpty());
        for (qsizetype i = 1; i < completed.size(); ++i) {
            QVERIFY2(completed.at(i) >= completed.at(i - 1), qPrintable(QStringLiteral("progress went back at %1").arg(i)));
        }
        QCOMPARE(total, qint64(10));
        QCOMPARE(completed.last(), total);
    }

    void testPropagatorDeletedMidUpload()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), randomBytes(10));
        QPointer<QNetworkReply> hanging;
        server->patchOverride = [&hanging](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            hanging = new FakeHangingReply(op, request, parent);
            return hanging;
        };
        fakeFolder->scheduleSync();
        QTRY_VERIFY_WITH_TIMEOUT(hanging, 10000);
        const auto before = server->log.size();
        // the folder, its engine and its propagator go while a chunk is on the way
        fakeFolder.reset();
        QTest::qWait(100);
        QCOMPARE(server->log.size(), before);
    }

    /*
     * Behaviour the extraction changed on purpose (the old propagator asserts, hangs or sends the PATCH
     * after the abort in these cases):
     */
    void testPropagatorResumeOfAnUploadTheServerHoldsNothingOf()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        // the creation request's bytes are not kept, and the next request is lost
        server->requestHook = [&server](const QByteArray &verb, QNetworkAccessManager::Operation, const QNetworkRequest &, QObject *) -> QNetworkReply * {
            server->acceptLimit = verb == "POST" ? 0 : -1;
            return nullptr;
        };
        server->patchOverride = [](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return dropConnection(op, request, parent);
        };
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        QVERIFY(fakeFolder->syncJournal()->getUploadInfo(QStringLiteral("A/tus"))._valid);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")).size(), 0);
        server->requestHook = nullptr;
        server->patchOverride = nullptr;
        server->takeLog();

        // the HEAD says 0: the upload continues at 0 with a PATCH, and does not create a second one
        fakeFolder->syncJournal()->wipeErrorBlacklist();
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        const QStringList requests = tusLines(server->takeLog());
        QCOMPARE(requests.size(), 4);
        QCOMPARE(verbOfLine(requests.at(0)), QStringLiteral("HEAD"));
        QCOMPARE(verbOfLine(requests.at(1)), QStringLiteral("PATCH"));
        QCOMPARE(headerOf(requests.at(1), QStringLiteral("upload-offset")), QStringLiteral("0"));
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QCOMPARE(server->uploads().size(), 1);
    }

    void testPropagatorAbortDuringTheResumeHead()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 1 ? dropConnection(op, request, parent) : nullptr;
        };
        bool ok = false;
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(!ok);
        server->takeLog();

        // the HEAD of the resume never answers, and the engine is told to stop: the request is cancelled and the sync ends
        auto *engine = fakeFolder->syncEngine();
        QPointer<QNetworkReply> hanging;
        server->requestHook = [&](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                  QObject *parent) -> QNetworkReply * {
            if (verb == "HEAD" && !hanging) {
                hanging = new FakeHangingReply(op, request, parent);
                QTimer::singleShot(20, engine, [engine] { engine->abort(QStringLiteral("test")); });
                return hanging;
            }
            return nullptr;
        };
        fakeFolder->syncJournal()->wipeErrorBlacklist();
        QVERIFY(syncWithin(*fakeFolder, &ok, 5s));
        QVERIFY(!ok);
        QVERIFY(!hanging || hanging->isFinished());
        QCOMPARE(tusLines(server->takeLog()).size(), 1);

        server->requestHook = nullptr;
        fakeFolder->syncJournal()->wipeErrorBlacklist();
        QVERIFY(syncWithin(*fakeFolder, &ok));
        QVERIFY(ok);
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QCOMPARE(server->uploads().size(), 1);
    }

    void testPropagatorRandomFaults_data()
    {
        QTest::addColumn<int>("seed");
        QTest::addColumn<int>("chunk");
        for (int seed = 1; seed <= 12; ++seed) {
            QTest::addRow("seed %d, chunks of 4", seed) << seed << 4;
            QTest::addRow("seed %d, no chunk limit", seed) << seed << 0;
        }
    }

    void testPropagatorRandomFaults()
    {
        QFETCH(int, seed);
        QFETCH(int, chunk);
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(chunk, server);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(23, seed);
        writeLocal(*fakeFolder, QStringLiteral("A/tus"), content);
        auto rng = std::make_shared<QRandomGenerator>(seed);
        auto faults = std::make_shared<bool>(true);
        // a body that the server keeps nothing of is the one thing the old propagator can't continue from
        injectFaults(*server, rng, faults, 1);
        bool ok = false;
        int syncs = 0;
        // the faults stop after a while: the upload must complete then
        for (; syncs < 40 && !ok; ++syncs) {
            if (syncs == 20) {
                *faults = false;
            }
            fakeFolder->syncJournal()->wipeErrorBlacklist();
            QVERIFY(syncWithin(*fakeFolder, &ok));
            // whatever happened, the server holds only prefixes of the file, never more than the file
            QVERIFY(onlyPrefixesOf(*server, content));
            QCOMPARE(server->offsetMismatches, 0);
        }
        QVERIFY2(ok, "the upload never completed");
        QCOMPARE(serverData(*server, QStringLiteral("/A/tus")), content);
        QCOMPARE(fakeFolder->currentRemoteState().find(QStringLiteral("A/tus"))->contentSize, qint64(23));
        verifyRecord(*fakeFolder, QStringLiteral("A/tus"));
    }

    /*
     * Job level: TusUploadJob on its own, as the File Provider's transfer manager will use it.
     */
    void testJobChunkBoundaries_data()
    {
        QTest::addColumn<int>("size");
        QTest::addColumn<int>("chunk");
        QTest::addColumn<QStringList>("expectedChunks");
        QTest::newRow("exactly two chunks") << 8 << 4 << QStringList{QStringLiteral("0+4"), QStringLiteral("4+4")};
        QTest::newRow("exactly one chunk") << 4 << 4 << QStringList{QStringLiteral("0+4")};
        QTest::newRow("one byte over") << 5 << 4 << QStringList{QStringLiteral("0+4"), QStringLiteral("4+1")};
        QTest::newRow("one byte short of two") << 7 << 4 << QStringList{QStringLiteral("0+4"), QStringLiteral("4+3")};
        QTest::newRow("one byte") << 1 << 4 << QStringList{QStringLiteral("0+1")};
        QTest::newRow("bytewise") << 3 << 1 << QStringList{QStringLiteral("0+1"), QStringLiteral("1+1"), QStringLiteral("2+1")};
        QTest::newRow("smaller than the chunk") << 3 << 100 << QStringList{QStringLiteral("0+3")};
        QTest::newRow("empty") << 0 << 4 << QStringList{QStringLiteral("0+0")};
        QTest::newRow("no limit") << 9 << 0 << QStringList{QStringLiteral("0+9")};
    }

    void testJobChunkBoundaries()
    {
        QFETCH(int, size);
        QFETCH(int, chunk);
        QFETCH(QStringList, expectedChunks);
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(chunk, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(size);
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, content, fakeFolder.get(), devices);
        QSignalSpy finished(job, &TusUploadJob::finished);
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(job->error(), QNetworkReply::NoError);
        QCOMPARE(chunks(*devices), expectedChunks);
        QCOMPARE(job->offset(), qint64(size));
        QCOMPARE(serverData(*server, QStringLiteral("/A/new")), content);
        QCOMPARE(confirmed.size(), expectedChunks.size());
        QCOMPARE(confirmed.last().first().toLongLong(), qint64(size));
        QCOMPARE(finished.size(), 1);
    }

    void testJobChunkSizeChangesBetweenRuns()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(13);
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 2 ? dropConnection(op, request, parent) : nullptr;
        };
        auto *first = makeJob(*fakeFolder, content, fakeFolder.get());
        QSignalSpy firstFinished(first, &TusUploadJob::finished);
        first->start();
        QVERIFY(firstFinished.wait());
        QCOMPARE(first->offset(), qint64(8));

        // the limit is read per chunk, not once per upload
        fakeFolder->account()->setCapabilities({fakeFolder->account()->url(), tusCapabilities(3)});
        auto devices = std::make_shared<Devices>();
        auto *second = makeJob(*fakeFolder, content, fakeFolder.get(), devices);
        second->setResumeUrl(first->uploadUrl());
        QSignalSpy secondFinished(second, &TusUploadJob::finished);
        second->start();
        QVERIFY(secondFinished.wait());
        QCOMPARE(second->error(), QNetworkReply::NoError);
        QCOMPARE(chunks(*devices), (QStringList{QStringLiteral("8+3"), QStringLiteral("11+2")}));
        QCOMPARE(serverData(*server, QStringLiteral("/A/new")), content);
        QCOMPARE(server->offsetMismatches, 0);
    }

    void testJobResumeAtEveryOffsetTheServerMayReport_data()
    {
        QTest::addColumn<int>("held");
        for (int held = 0; held <= 10; ++held) {
            QTest::addRow("%d of 10", held) << held;
        }
    }

    void testJobResumeAtEveryOffsetTheServerMayReport()
    {
        QFETCH(int, held);
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(0, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        // the first job's creation request carries all 10 bytes and leaves @held of them on the server; it then stops
        server->acceptLimit = held;
        auto *first = makeJob(*fakeFolder, content, fakeFolder.get());
        connect(first, &TusUploadJob::offsetConfirmed, first, &TusUploadJob::abort);
        first->start();
        QTRY_VERIFY(!first->uploadUrl().isEmpty());
        QTRY_COMPARE(serverData(*server, QStringLiteral("/A/new")).size(), held);
        server->acceptLimit = -1;
        server->takeLog();

        // the resumed upload goes in chunks of 4
        fakeFolder->account()->setCapabilities({fakeFolder->account()->url(), tusCapabilities(4)});
        auto devices = std::make_shared<Devices>();
        auto *second = makeJob(*fakeFolder, content, fakeFolder.get(), devices);
        second->setResumeUrl(first->uploadUrl());
        QSignalSpy finished(second, &TusUploadJob::finished);
        QSignalSpy confirmed(second, &TusUploadJob::offsetConfirmed);
        second->start();
        QVERIFY(finished.wait());
        QCOMPARE(finished.size(), 1);
        QCOMPARE(second->error(), QNetworkReply::NoError);
        QCOMPARE(second->offset(), qint64(10));
        QCOMPARE(serverData(*server, QStringLiteral("/A/new")), content);
        QCOMPARE(server->uploads().size(), 1);
        QCOMPARE(server->offsetMismatches, 0);
        // the first confirmed offset is the HEAD's; the chunks start there
        QCOMPARE(confirmed.first().first().toLongLong(), qint64(held));
        const QStringList log = server->takeLog();
        QCOMPARE(verbOfLine(log.first()), QStringLiteral("HEAD"));
        qint64 expectedOffset = held;
        for (qsizetype i = 1; i < log.size(); ++i) {
            QCOMPARE(verbOfLine(log.at(i)), QStringLiteral("PATCH"));
            QCOMPARE(headerOf(log.at(i), QStringLiteral("upload-offset")).toLongLong(), expectedOffset);
            expectedOffset += bodyOf(log.at(i));
        }
        QCOMPARE(expectedOffset, qint64(10));
        // a complete upload is not touched again
        QCOMPARE(log.size(), held == 10 ? 1 : 1 + (10 - held + 3) / 4);
    }

    void testJobResumeOfAnUploadTheServerForgot()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get(), devices);
        job->setResumeUrl(QUrl(fakeFolder->account()->url().toString() + QStringLiteral("/tus/999")));
        QSignalSpy finished(job, &TusUploadJob::finished);
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        job->start();
        QVERIFY(finished.wait());
        // the caller decides: the job neither creates a new upload nor opens the file
        QCOMPARE(finished.size(), 1);
        QVERIFY(job->error() != QNetworkReply::NoError);
        QCOMPARE(job->httpStatusCode(), 404);
        QVERIFY(confirmed.isEmpty());
        QCOMPARE(job->offset(), qint64(0));
        QCOMPARE(job->uploadUrl().toString(), fakeFolder->account()->url().toString() + QStringLiteral("/tus/999"));
        QVERIFY(devices->requested.isEmpty());
        QCOMPARE(server->takeLog().size(), 1);
    }

    /*
     * A server offset beyond the size ends the job. (Before, the job, like the propagator before the
     * extraction, sent PATCHes of a negative length for ever.)
     */
    void testJobServerOffsetBeyondTheSizeEndsTheJob()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        server->acceptLimit = 4;
        auto *first = makeJob(*fakeFolder, content, fakeFolder.get());
        connect(first, &TusUploadJob::offsetConfirmed, first, &TusUploadJob::abort);
        first->start();
        QTRY_VERIFY(!first->uploadUrl().isEmpty());
        server->acceptLimit = -1;
        server->takeLog();
        // the file on disk is shorter than what the server holds (it was truncated since the first run)
        auto devices = std::make_shared<Devices>();
        auto *second = makeJob(*fakeFolder, content.left(3), fakeFolder.get(), devices);
        second->setResumeUrl(first->uploadUrl());
        QSignalSpy finished(second, &TusUploadJob::finished);
        QSignalSpy confirmed(second, &TusUploadJob::offsetConfirmed);
        second->start();
        QVERIFY(finished.wait());
        QTest::qWait(50);
        QCOMPARE(finished.size(), 1);
        QCOMPARE(second->error(), QNetworkReply::ProtocolFailure);
        QVERIFY(second->errorString().contains(QLatin1String("4")));
        QVERIFY(!second->lastRequest());
        QVERIFY(confirmed.isEmpty());
        QCOMPARE(second->offset(), qint64(0));
        // the HEAD only: nothing opened, nothing sent after it
        QVERIFY(devices->requested.isEmpty());
        const QStringList log = server->takeLog();
        QCOMPARE(log.size(), 1);
        QCOMPARE(verbOfLine(log.first()), QStringLiteral("HEAD"));
    }

    /*
     * DEFECT, pinned as it is (the propagator before the extraction behaved the same way): the job has no
     * guard against a server that makes no progress. It asks for chunk after chunk, for ever; here the test
     * stops it after a few confirmations. When the job learns to stop, this test is to say how.
     */
    void testJobServerThatKeepsNothingIsNotStopped()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        server->acceptLimit = 0;
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get());
        QSignalSpy finished(job, &TusUploadJob::finished);
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        connect(job, &TusUploadJob::offsetConfirmed, this, [&] {
            if (confirmed.size() >= 4) {
                job->abort();
            }
        });
        job->start();
        QTRY_VERIFY_WITH_TIMEOUT(confirmed.size() >= 4, 5000);
        QCOMPARE(finished.size(), 0);
        for (const auto &args : confirmed) {
            QCOMPARE(args.first().toLongLong(), qint64(0));
        }
    }

    void testJobTimeoutsOfEveryChunkAreRetriedWithoutLimit()
    {
        // The header says "only try once"; what the HEAD limits is one query per timeout, not the number of
        // timeouts. A server that answers the HEAD but times out the PATCH is asked again and again.
        // Pinned as before the extraction; the test stops it after three rounds.
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        server->patchOverride = [](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return failWith(QNetworkReply::TimeoutError, op, request, parent);
        };
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get());
        QSignalSpy finished(job, &TusUploadJob::finished);
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        connect(job, &TusUploadJob::offsetConfirmed, this, [&] {
            if (confirmed.size() >= 4) {
                job->abort();
            }
        });
        job->start();
        QTRY_VERIFY_WITH_TIMEOUT(confirmed.size() >= 4, 5000);
        QCOMPARE(finished.size(), 0);
        QStringList verbs;
        for (const auto &line : server->takeLog()) {
            verbs.append(verbOfLine(line));
        }
        QCOMPARE(verbs,
            (QStringList{QStringLiteral("POST"), QStringLiteral("PATCH"), QStringLiteral("HEAD"), QStringLiteral("PATCH"), QStringLiteral("HEAD"),
                QStringLiteral("PATCH"), QStringLiteral("HEAD")}));
    }

    void testJobHeadersOnEveryRequest()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(3, server, false);
        QVERIFY(fakeFolder);
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get());
        job->setHeaders({{"X-OC-Mtime", "1700000000"}, {"If-Match", "\"abc\""}, {"OC-Conflict", "1"}});
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(job->error(), QNetworkReply::NoError);
        const QStringList log = server->takeLog();
        QCOMPARE(log.size(), 4);
        qint64 offset = 0;
        for (qsizetype i = 0; i < log.size(); ++i) {
            const QString &line = log.at(i);
            QCOMPARE(verbOfLine(line), i == 0 ? QStringLiteral("POST") : QStringLiteral("PATCH"));
            QCOMPARE(headerOf(line, QStringLiteral("if-match")), QStringLiteral("\"abc\""));
            QCOMPARE(headerOf(line, QStringLiteral("x-oc-mtime")), QStringLiteral("1700000000"));
            QCOMPARE(headerOf(line, QStringLiteral("oc-conflict")), QStringLiteral("1"));
            QCOMPARE(headerOf(line, QStringLiteral("tus-resumable")), QStringLiteral("1.0.0"));
            QCOMPARE(headerOf(line, QStringLiteral("content-type")), QStringLiteral("application/offset+octet-stream"));
            QCOMPARE(headerOf(line, QStringLiteral("content-length")).toLongLong(), bodyOf(line));
            QCOMPARE(headerOf(line, QStringLiteral("upload-offset")).toLongLong(), offset);
            offset += bodyOf(line);
        }
        QCOMPARE(headerOf(log.first(), QStringLiteral("upload-length")), QStringLiteral("10"));
        QCOMPARE(headerOf(log.first(), QStringLiteral("upload-metadata")), QStringLiteral("filename:/A/new,checksum:SHA1 abc,mtime:1700000000"));
        QVERIFY(headerOf(log.at(1), QStringLiteral("upload-metadata")).isEmpty());
        QVERIFY(headerOf(log.at(1), QStringLiteral("upload-length")).isEmpty());
    }

    void testJobHeadRequestsCarryNoUploadHeaders()
    {
        // the resume HEAD and the HEAD after a timeout: only Tus-Resumable at most, never the caller's headers, never a body
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        int patches = 0;
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 1 ? dropConnection(op, request, parent) : nullptr;
        };
        auto *first = makeJob(*fakeFolder, content, fakeFolder.get());
        first->setHeaders({{"If-Match", "\"abc\""}});
        QSignalSpy firstFinished(first, &TusUploadJob::finished);
        first->start();
        QVERIFY(firstFinished.wait());
        server->takeLog();

        auto devices = std::make_shared<Devices>();
        auto *second = makeJob(*fakeFolder, content, fakeFolder.get(), devices);
        second->setHeaders({{"If-Match", "\"abc\""}});
        second->setResumeUrl(first->uploadUrl());
        QSignalSpy secondFinished(second, &TusUploadJob::finished);
        second->start();
        QVERIFY(secondFinished.wait());
        const QStringList log = server->takeLog();
        QCOMPARE(log.first(), QStringLiteral("HEAD <account>/tus/1 [] body=0"));
        for (qsizetype i = 1; i < log.size(); ++i) {
            QCOMPARE(headerOf(log.at(i), QStringLiteral("if-match")), QStringLiteral("\"abc\""));
        }
    }

    void testJobTimeoutOnTheOffsetQueryEndsTheJob()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        server->requestHook = [](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                  QObject *parent) -> QNetworkReply * {
            return verb == "POST" ? nullptr : failWith(QNetworkReply::TimeoutError, op, request, parent);
        };
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get());
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QTest::qWait(30);
        // PATCH timed out, the HEAD timed out: it is asked once, then the job fails with the offset it had
        QCOMPARE(finished.size(), 1);
        QCOMPARE(job->error(), QNetworkReply::TimeoutError);
        QCOMPARE(job->offset(), qint64(4));
        const QStringList log = server->takeLog();
        QCOMPARE(log.size(), 3);
        QCOMPARE(verbOfLine(log.at(1)), QStringLiteral("PATCH"));
        QCOMPARE(verbOfLine(log.at(2)), QStringLiteral("HEAD"));
    }

    void testJobTimeoutOfTheCreationEndsTheJob()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        server->requestHook = [](const QByteArray &, QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return failWith(QNetworkReply::TimeoutError, op, request, parent);
        };
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get());
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QTest::qWait(30);
        // there is no upload URL to ask: no HEAD
        QCOMPARE(finished.size(), 1);
        QCOMPARE(job->error(), QNetworkReply::TimeoutError);
        QVERIFY(job->uploadUrl().isEmpty());
        QCOMPARE(server->takeLog().size(), 1);
    }

    void testJobTimeoutRecoveryClosesTheDeviceAndAsksNoFactoryForTheHead()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        int patches = 0;
        // the second PATCH (4+4) times out, and the server did not get it
        server->patchOverride = [&patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            return ++patches == 1 ? failWith(QNetworkReply::TimeoutError, op, request, parent) : nullptr;
        };
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, content, fakeFolder.get(), devices);
        QList<bool> openAtConfirmed;
        connect(job, &TusUploadJob::offsetConfirmed, this, [&] { openAtConfirmed.append(devices->anyOpen()); });
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(job->error(), QNetworkReply::NoError);
        // the HEAD asked for no device: the chunk is requested again, once per PATCH that is sent
        QCOMPARE(chunks(*devices), (QStringList{QStringLiteral("0+4"), QStringLiteral("4+4"), QStringLiteral("4+4"), QStringLiteral("8+2")}));
        for (bool open : openAtConfirmed) {
            QVERIFY(!open);
        }
        QCOMPARE(openAtConfirmed.size(), 4);
        QVERIFY(!devices->anyOpen());
        QCOMPARE(serverData(*server, QStringLiteral("/A/new")), content);
    }

    void testJobTimeoutThatTheServerAppliedIsNotRepeated()
    {
        // the reply is lost but the server has the chunk: the HEAD reveals it, and the chunk isn't sent twice
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        int applied = 0;
        server->lostReply = [&applied](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                QObject *parent) -> QNetworkReply * {
            return verb == "PATCH" && ++applied == 1 ? failWith(QNetworkReply::TimeoutError, op, request, parent) : nullptr;
        };
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, content, fakeFolder.get(), devices);
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(job->error(), QNetworkReply::NoError);
        QCOMPARE(chunks(*devices), (QStringList{QStringLiteral("0+4"), QStringLiteral("4+4"), QStringLiteral("8+2")}));
        QCOMPARE(serverData(*server, QStringLiteral("/A/new")), content);
        QCOMPARE(server->offsetMismatches, 0);
        QCOMPARE(server->uploads().size(), 1);
    }

    void testJobAbortDuringTheCreation()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        QPointer<QNetworkReply> hanging;
        server->requestHook = [&hanging](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                  QObject *parent) -> QNetworkReply * {
            if (verb == "POST") {
                hanging = new FakeHangingReply(op, request, parent);
                return hanging;
            }
            return nullptr;
        };
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get(), devices);
        QSignalSpy finished(job, &TusUploadJob::finished);
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        job->start();
        QTRY_VERIFY(hanging);
        job->abort();
        QVERIFY(hanging->isFinished());
        QTest::qWait(50);
        QCOMPARE(finished.size(), 0);
        QCOMPARE(confirmed.size(), 0);
        QCOMPARE(server->log.size(), 1);
        QVERIFY(job->uploadUrl().isEmpty());
        QVERIFY(!devices->anyOpen());
    }

    void testJobAbortDuringTheResumeHead()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        QPointer<QNetworkReply> hanging;
        server->requestHook = [&hanging](const QByteArray &verb, QNetworkAccessManager::Operation op, const QNetworkRequest &request,
                                  QObject *parent) -> QNetworkReply * {
            if (verb == "HEAD") {
                hanging = new FakeHangingReply(op, request, parent);
                return hanging;
            }
            return nullptr;
        };
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get(), devices);
        job->setResumeUrl(QUrl(fakeFolder->account()->url().toString() + QStringLiteral("/tus/1")));
        QSignalSpy finished(job, &TusUploadJob::finished);
        QPointer<AbstractNetworkJob> request;
        connect(job, &TusUploadJob::requestStarted, this, [&request](AbstractNetworkJob *started) { request = started; });
        job->start();
        QTRY_VERIFY(hanging);
        job->abort();
        QVERIFY(hanging->isFinished());
        QTest::qWait(50);
        QCOMPARE(finished.size(), 0);
        QVERIFY(devices->requested.isEmpty());
        QCOMPARE(server->log.size(), 1);
        // the request is gone, not left running
        QVERIFY(!request);
    }

    void testJobQueueBlockedThenUnblocked()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        guard.block();
        auto *job = makeJob(*fakeFolder, content, fakeFolder.get());
        QSignalSpy finished(job, &TusUploadJob::finished);
        QSignalSpy started(job, &TusUploadJob::requestStarted);
        job->start();
        QTest::qWait(50);
        // the creation waits in the queue: nothing is sent, nothing reported
        QVERIFY(server->log.isEmpty());
        QCOMPARE(finished.size(), 0);
        QCOMPARE(started.size(), 1);
        QVERIFY(guard.unblock());
        QVERIFY(finished.wait());
        QCOMPARE(finished.size(), 1);
        QCOMPARE(job->error(), QNetworkReply::NoError);
        QCOMPARE(serverData(*server, QStringLiteral("/A/new")), content);
        QCOMPARE(server->uploads().size(), 1);
        QCOMPARE(server->log.size(), 3);
    }

    void testJobQueueBlockedBetweenChunks()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, content, fakeFolder.get(), devices);
        QSignalSpy finished(job, &TusUploadJob::finished);
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        // the queue is blocked as soon as the first chunk is confirmed: the second waits
        connect(job, &TusUploadJob::offsetConfirmed, this, [&guard] { guard.block(); }, Qt::SingleShotConnection);
        job->start();
        QTRY_COMPARE(confirmed.size(), 1);
        QTest::qWait(50);
        QCOMPARE(server->log.size(), 1);
        QCOMPARE(finished.size(), 0);
        QCOMPARE(job->offset(), qint64(4));
        QVERIFY(guard.unblock());
        QVERIFY(finished.wait());
        QCOMPARE(job->error(), QNetworkReply::NoError);
        QCOMPARE(serverData(*server, QStringLiteral("/A/new")), content);
        QCOMPARE(server->offsetMismatches, 0);
        QCOMPARE(chunks(*devices), (QStringList{QStringLiteral("0+4"), QStringLiteral("4+4"), QStringLiteral("8+2")}));
        QVERIFY(!devices->anyOpen());
    }

    void testJobQueueClearedBetweenChunksLeavesAResumableUpload()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(10);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, content, fakeFolder.get(), devices);
        QSignalSpy finished(job, &TusUploadJob::finished);
        QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
        connect(job, &TusUploadJob::offsetConfirmed, this, [&guard] { guard.block(); }, Qt::SingleShotConnection);
        job->start();
        QTRY_COMPARE(confirmed.size(), 1);
        QVERIFY(guard.clear());
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(job->error(), QNetworkReply::OperationCanceledError);
        QVERIFY(!job->lastRequest());
        QCOMPARE(job->offset(), qint64(4));
        QVERIFY(!job->uploadUrl().isEmpty());
        QCOMPARE(devices->handedOut.size(), 2);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!devices->handedOut.last());
        QCOMPARE(server->log.size(), 1);

        // nothing was lost: a job resumes it
        auto *second = makeJob(*fakeFolder, content, fakeFolder.get());
        second->setResumeUrl(job->uploadUrl());
        QSignalSpy secondFinished(second, &TusUploadJob::finished);
        second->start();
        QVERIFY(secondFinished.wait());
        QCOMPARE(second->error(), QNetworkReply::NoError);
        QCOMPARE(serverData(*server, QStringLiteral("/A/new")), content);
        QCOMPARE(server->offsetMismatches, 0);
        QCOMPARE(server->uploads().size(), 1);
    }

    void testJobQueueClearedWhileTheResumeHeadWaits()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        JobQueueGuard guard(fakeFolder->account()->jobQueue());
        guard.block();
        auto devices = std::make_shared<Devices>();
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get(), devices);
        job->setResumeUrl(QUrl(fakeFolder->account()->url().toString() + QStringLiteral("/tus/1")));
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(guard.clear());
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(job->error(), QNetworkReply::OperationCanceledError);
        QVERIFY(!job->lastRequest());
        QVERIFY(devices->requested.isEmpty());
        QVERIFY(server->log.isEmpty());
        QTest::qWait(30);
        QCOMPARE(finished.size(), 1);
    }

    void testJobProgressOnlyGrowsAndEndsAtTheSize()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get());
        QList<qint64> sent;
        QList<qint64> totals;
        connect(job, &TusUploadJob::progress, this, [&](qint64 bytesSent, qint64 total) {
            sent.append(bytesSent);
            totals.append(total);
        });
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QCOMPARE(sent, (QList<qint64>{4, 8, 10}));
        for (qint64 total : totals) {
            QCOMPARE(total, qint64(10));
        }
    }

    void testJobProgressNeverExceedsTheSizeUnderShortOffsets()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(0, server, false);
        QVERIFY(fakeFolder);
        server->acceptLimit = 3;
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get());
        QList<qint64> sent;
        connect(job, &TusUploadJob::progress, this, [&](qint64 bytesSent, qint64) { sent.append(bytesSent); });
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QVERIFY(!sent.isEmpty());
        for (qsizetype i = 0; i < sent.size(); ++i) {
            QVERIFY2(sent.at(i) <= 10, qPrintable(QString::number(sent.at(i))));
            QVERIFY(i == 0 || sent.at(i) >= sent.at(i - 1));
        }
        QCOMPARE(sent.last(), qint64(10));
    }

    void testJobLateProgressCountsFromItsOwnRequest()
    {
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(0, server, false);
        QVERIFY(fakeFolder);
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get());
        QList<qint64> sent;
        connect(job, &TusUploadJob::progress, this, [&](qint64 bytesSent, qint64) { sent.append(bytesSent); });
        // the reply reports its progress once more when the job already took over the new offset
        connect(job, &TusUploadJob::offsetConfirmed, this, [job] { Q_EMIT job->lastRequest()->reply()->uploadProgress(10, 10); });
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        QVERIFY(!sent.isEmpty());
        QCOMPARE(sent.last(), qint64(10));
    }

    void testJobFinishesOnceWhateverHappens_data()
    {
        QTest::addColumn<int>("scenario");
        QTest::newRow("success") << 0;
        QTest::newRow("conflict") << 1;
        QTest::newRow("timeout") << 2;
        QTest::newRow("dropped connection") << 3;
        QTest::newRow("server error") << 4;
        QTest::newRow("no device") << 5;
    }

    void testJobFinishesOnceWhateverHappens()
    {
        QFETCH(int, scenario);
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        auto patches = std::make_shared<int>(0);
        server->patchOverride = [scenario, patches](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QObject *parent) -> QNetworkReply * {
            // a timeout is recovered from, and the next request goes through
            if (scenario == 2 && ++*patches > 1) {
                return nullptr;
            }
            switch (scenario) {
            case 1:
                return new FakeErrorReply(op, request, parent, 409);
            case 2:
                return failWith(QNetworkReply::TimeoutError, op, request, parent);
            case 3:
                return dropConnection(op, request, parent);
            case 4:
                return new FakeErrorReply(op, request, parent, 503);
            }
            return nullptr;
        };
        auto devices = std::make_shared<Devices>();
        if (scenario == 5) {
            devices->failAt = 1;
        }
        auto *job = makeJob(*fakeFolder, randomBytes(10), fakeFolder.get(), devices);
        QSignalSpy finished(job, &TusUploadJob::finished);
        job->start();
        QVERIFY(finished.wait());
        // nothing follows a finish: no second signal, no further request
        const auto requests = server->log.size();
        QTest::qWait(100);
        QCOMPARE(finished.size(), 1);
        QCOMPARE(server->log.size(), requests);
        QCOMPARE(job->error() == QNetworkReply::NoError, scenario == 0 || scenario == 2);
        QVERIFY(!devices->anyOpen());
    }

    void testJobDeviceFactoryOverUploadDevice()
    {
        // what the File Provider's transfer manager does: the factory hands out the library's UploadDevice over a file
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(4, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(11);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("source"));
        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(content);
        }
        QList<QPointer<QIODevice>> devices;
        auto factory = [&](qint64 offset, qint64 size, QString *error) -> std::unique_ptr<QIODevice> {
            auto device = std::make_unique<UploadDevice>(path, offset, size);
            if (!device->open(QIODevice::ReadOnly)) {
                *error = device->errorString();
                return nullptr;
            }
            devices.append(device.get());
            return device;
        };
        TusUploadJob job(fakeFolder->account(), fakeFolder->account()->davUrl(), QStringLiteral("/A/new"), factory, content.size(), 1700000000, "SHA1:abc");
        job.setHeaders({{"X-OC-Mtime", "1700000000"}});
        QSignalSpy finished(&job, &TusUploadJob::finished);
        job.start();
        QVERIFY(finished.wait());
        QCOMPARE(job.error(), QNetworkReply::NoError);
        QCOMPARE(devices.size(), 3);
        QCOMPARE(serverData(*server, QStringLiteral("/A/new")), content);
        for (const auto &device : devices) {
            QVERIFY(!device || !device->isOpen());
        }
        // a file that went away: the factory fails, and so does the job, with the factory's message
        QVERIFY(QFile::remove(path));
        TusUploadJob second(fakeFolder->account(), fakeFolder->account()->davUrl(), QStringLiteral("/A/new2"), factory, content.size(), 1700000000, "SHA1:abc");
        QSignalSpy secondFinished(&second, &TusUploadJob::finished);
        second.start();
        QCOMPARE(secondFinished.size(), 1);
        QCOMPARE(second.error(), QNetworkReply::UnknownContentError);
        QVERIFY(!second.errorString().isEmpty());
    }

    void testJobRandomFaults_data()
    {
        QTest::addColumn<int>("seed");
        QTest::addColumn<int>("chunk");
        for (int seed = 1; seed <= 30; ++seed) {
            QTest::addRow("seed %d, chunks of 5", seed) << seed << 5;
            QTest::addRow("seed %d, no chunk limit", seed) << seed << 0;
        }
    }

    void testJobRandomFaults()
    {
        QFETCH(int, seed);
        QFETCH(int, chunk);
        std::unique_ptr<FakeTusServer> server;
        auto fakeFolder = tusFolder(chunk, server, false);
        QVERIFY(fakeFolder);
        const QByteArray content = randomBytes(31, seed);
        auto rng = std::make_shared<QRandomGenerator>(seed);
        auto faults = std::make_shared<bool>(true);
        injectFaults(*server, rng, faults, 0);

        QUrl resumeUrl;
        bool completed = false;
        for (int attempt = 0; attempt < 60 && !completed; ++attempt) {
            if (attempt == 30) {
                *faults = false;
            }
            auto devices = std::make_shared<Devices>();
            auto *job = makeJob(*fakeFolder, content, fakeFolder.get(), devices);
            if (!resumeUrl.isEmpty()) {
                job->setResumeUrl(resumeUrl);
            }
            QSignalSpy finished(job, &TusUploadJob::finished);
            QSignalSpy confirmed(job, &TusUploadJob::offsetConfirmed);
            QList<qint64> sent;
            connect(job, &TusUploadJob::progress, this, [&sent](qint64 bytesSent, qint64) { sent.append(bytesSent); });
            job->start();
            QVERIFY(finished.wait(10000));
            QTest::qWait(0);
            QCOMPARE(finished.size(), 1);
            QVERIFY(!devices->anyOpen());
            for (qint64 value : std::as_const(sent)) {
                QVERIFY(value >= 0 && value <= content.size());
            }
            for (const auto &args : confirmed) {
                QVERIFY(args.first().toLongLong() >= 0 && args.first().toLongLong() <= content.size());
            }
            // never corrupts, never more than the file, and never an offset the server did not hold
            QVERIFY(onlyPrefixesOf(*server, content));
            QCOMPARE(server->offsetMismatches, 0);
            if (job->error() == QNetworkReply::NoError) {
                completed = true;
                QCOMPARE(job->offset(), qint64(content.size()));
            } else {
                // a failure is one of the injected ones, with a status that says so
                const auto error = job->error();
                QVERIFY2(error == QNetworkReply::RemoteHostClosedError || error == QNetworkReply::TimeoutError || error == QNetworkReply::InternalServerError,
                    qPrintable(QString::number(error)));
                QVERIFY(!job->errorString().isEmpty());
                if (!job->uploadUrl().isEmpty()) {
                    resumeUrl = job->uploadUrl();
                }
            }
            delete job;
        }
        QVERIFY2(completed, "the upload never completed");
        // exactly the file, once: the complete upload for the path holds the content
        QCOMPARE(serverData(*server, QStringLiteral("/A/new")), content);
        const FileInfo *file = fakeFolder->currentRemoteState().find(QStringLiteral("A/new"));
        QVERIFY(file);
        QCOMPARE(file->contentSize, qint64(content.size()));
    }
};

QTEST_GUILESS_MAIN(TestTusUploadJob)
#include "testtusuploadjob.moc"
