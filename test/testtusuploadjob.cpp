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
            return create(op, request, payload, parent);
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
            return new FakeErrorReply(op, request, parent, 409);
        }
        return accept(op, request, upload, payload, parent, 204);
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

    /// The server receives the rest of an upload by other means (a reply that never arrived).
    void completeUpload(const QString &location, const QByteArray &rest)
    {
        Upload &upload = _uploads[location];
        upload.data.append(rest);
        Q_ASSERT(upload.data.size() == upload.length);
        finish(upload);
    }

private:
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
};

QTEST_GUILESS_MAIN(TestTusUploadJob)
#include "testtusuploadjob.moc"
