// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "fakeserverprobe.h"

#include "domaincontroller.h"
#include "fileproviderhost.h"
#include "itemstore.h"
#include "probehost.h"
#include "remotechangescanner.h"
#include "spacebackend.h"

#include "account.h"
#include "common/checksumalgorithms.h"
#include "common/utility.h"

#include "testutils/syncenginetestutils.h"
#include "testutils/testutils.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMetaEnum>
#include <QRegularExpression>

using namespace OCC;
using namespace OCC::FileProvider;
using namespace std::chrono_literals;

Q_LOGGING_CATEGORY(lcProbeFake, "fpprobe.fake", QtInfoMsg)

namespace {

/// 2026-01-01T00:00:00Z, the mtime of every seeded item
constexpr qint64 seedMtime = 1767225600;
/// the largest add/edit: its checksum is computed on the main thread, which the gate measures for stalls
constexpr quint64 maxFileSize = 64ull * 1024 * 1024;
/// a stall worth a log line of its own
constexpr qint64 stallWarningMs = 1000;

QString displayNameFor(const QString &spaceKey)
{
    QString name = spaceKey;
    if (!name.isEmpty()) {
        name[0] = name[0].toUpper();
    }
    return name;
}

QString keyForSpaceId(const QString &spaceId)
{
    for (const auto &key : FakeServerProbe::spaceKeys()) {
        if (FakeServerProbe::spaceIdFor(key) == spaceId) {
            return key;
        }
    }
    return spaceId;
}

QString errorName(const Error &error)
{
    return RecordingBackend::errorName(error);
}

/// Deterministic ids, etags, mtimes and checksums for the seeded tree (path: from the fake server's root).
void finishSeed(FileInfo &node, const QString &path)
{
    if (!path.isEmpty()) {
        node.fileId = "fp" + QCryptographicHash::hash(("id:" + path).toUtf8(), QCryptographicHash::Sha1).toHex().left(16);
        node.etag = QCryptographicHash::hash(("etag:" + path).toUtf8(), QCryptographicHash::Sha1).toHex().left(16);
        node.setLastModifiedFromSecondsUTC(seedMtime);
        if (!node.isDir) {
            node.checksums = "SHA1:" + FakeServerProbe::contentSha1(node.contentSize, node.contentChar);
        }
    }
    for (auto it = node.children.begin(); it != node.children.end(); ++it) {
        finishSeed(it.value(), path.isEmpty() ? it.key() : path + QLatin1Char('/') + it.key());
    }
}

/// The host of the domain: the loopback host in tests, else the real one, but only inside an app with the extension.
FileProviderHost *createHost()
{
    if (qEnvironmentVariableIsEmpty("OWNCLOUD_FILEPROVIDER_TEST_ROOT")) {
        const QString extension = QCoreApplication::applicationDirPath() + QStringLiteral("/../PlugIns/FileProviderExt.appex");
        if (!QFileInfo(extension).isDir()) {
            qCWarning(lcProbeFake) << "No File Provider extension at" << extension << "- the probe must run from the app bundle";
            return nullptr;
        }
    }
    return createFileProviderHost(FakeServerProbe::domainId(), nullptr);
}

/// "a/b/c" -> "a/b"; "c" -> ""
QString parentOf(const QString &path)
{
    const auto slash = path.lastIndexOf(QLatin1Char('/'));
    return slash < 0 ? QString() : path.left(slash);
}

QString nameOf(const QString &path)
{
    return path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
}

bool validRelativePath(const QString &path)
{
    if (path.isEmpty()) {
        return false;
    }
    const auto components = path.split(QLatin1Char('/'));
    for (const auto &component : components) {
        if (component.isEmpty() || component == QLatin1String(".") || component == QLatin1String("..")) {
            return false;
        }
    }
    return true;
}

/// The HTTP verb of a request to the fake server.
QByteArray requestVerb(QNetworkAccessManager::Operation op, const QNetworkRequest &request)
{
    const auto custom = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
    if (!custom.isEmpty()) {
        return custom.toUpper();
    }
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
        return {};
    }
}

char nextLetter(char c)
{
    if (c >= 'a' && c < 'z') {
        return static_cast<char>(c + 1);
    }
    if (c >= 'A' && c < 'Z') {
        return static_cast<char>(c + 1);
    }
    return c == 'Z' ? 'A' : 'a';
}

} // namespace

namespace OCC::FileProvider {

/** A real SpaceBackend that reports its start() and counts its scan passes.
 *
 * Scan accounting: requestScan() while a pass runs queues a follow-up (SpaceBackend), so the pass
 * that sees everything changed before a request is the next one to start: the running pass's
 * successor, or the next pass when none runs (at once, or when the Space is started and online).
 */
class ProbeSpaceBackend : public SpaceBackend
{
public:
    ProbeSpaceBackend(FakeServerProbe *probe, const QString &spaceKey, Account *account, const SpaceRow &space, ItemStore *store, FileProviderHost *host,
        QObject *parent)
        : SpaceBackend(account, space, store, host, parent)
        , _probe(probe)
        , _spaceKey(spaceKey)
    {
    }

    void start(std::function<void(const Error &error, const Item &rootItem)> completion) override
    {
        SpaceBackend::start([probe = _probe, key = _spaceKey, completion](const Error &error, const Item &rootItem) {
            if (probe) {
                if (error) {
                    probe->report(QStringLiteral("SPACE_START_FAILED space=%1 error=%2 message=%3").arg(key, errorName(error), error.message));
                } else {
                    probe->report(QStringLiteral("SPACE_STARTED space=%1 root=%2").arg(key, rootItem.id));
                }
                probe->onSpaceStarted(key, !error);
            }
            completion(error, rootItem);
        });
    }

    /// The pass number (n of SCAN_DONE) that sees what changed before a request made now.
    qint64 passForRequestNow() const
    {
        // SpaceBackend's own scanner (its child): whether a pass is under way
        const auto *scanner = findChild<RemoteChangeScanner *>(QString(), Qt::FindDirectChildrenOnly);
        return _finished + (scanner && scanner->isRunning() ? 2 : 1);
    }
    qint64 finishedPasses() const { return _finished; }
    void onPassFinished() { ++_finished; }

private:
    QPointer<FakeServerProbe> _probe;
    QString _spaceKey;
    qint64 _finished = 0;
};

} // namespace OCC::FileProvider

QString FakeServerProbe::domainId()
{
    return QStringLiteral("fpprobe-fake");
}

QStringList FakeServerProbe::spaceKeys()
{
    return {QStringLiteral("alpha"), QStringLiteral("beta")};
}

QString FakeServerProbe::spaceIdFor(const QString &spaceKey)
{
    return QStringLiteral("fpprobe-") + spaceKey;
}

QString FakeServerProbe::pinActionId()
{
    return QStringLiteral("com.owncloud.fileprovider.action.pin");
}

QString FakeServerProbe::unpinActionId()
{
    return QStringLiteral("com.owncloud.fileprovider.action.unpin");
}

QByteArray FakeServerProbe::contentSha1(quint64 size, char c)
{
    QCryptographicHash hash(QCryptographicHash::Sha1);
    const QByteArray chunk(static_cast<qsizetype>(std::min<quint64>(size, 64 * 1024)), c);
    for (quint64 left = size; left > 0;) {
        const auto n = static_cast<qsizetype>(std::min<quint64>(left, static_cast<quint64>(chunk.size())));
        hash.addData(QByteArrayView(chunk.constData(), n));
        left -= static_cast<quint64>(n);
    }
    return hash.result().toHex();
}

FileInfo FakeServerProbe::seedTree()
{
    FileInfo root;

    root.createDir(QStringLiteral("alpha"));
    root.create(QStringLiteral("alpha/readme.txt"), 1000, 'R');
    root.createDir(QStringLiteral("alpha/docs"));
    root.create(QStringLiteral("alpha/docs/report.txt"), 4096, 'D');
    root.create(QStringLiteral("alpha/docs/notes.txt"), 300, 'N');
    root.createDir(QStringLiteral("alpha/media"));
    root.create(QStringLiteral("alpha/media/large.bin"), 1024 * 1024, 'L');
    root.createDir(QStringLiteral("alpha/big"));
    for (int i = 0; i < bigFolderEntries; ++i) {
        root.create(QStringLiteral("alpha/big/file-%1.txt").arg(i, 5, 10, QLatin1Char('0')), 32, static_cast<char>('a' + i % 26));
    }
    // two pairs that clash on a case-insensitive, normalisation-insensitive volume: one of each is withheld
    root.createDir(QStringLiteral("alpha/clash"));
    root.create(QStringLiteral("alpha/clash/README.md"), 10, 'U');
    root.create(QStringLiteral("alpha/clash/Readme.md"), 10, 'u');
    root.create(QStringLiteral("alpha/clash/Café.txt"), 10, 'e');
    root.create(QStringLiteral("alpha/clash/Café.txt"), 10, 'E');

    root.createDir(QStringLiteral("beta"));
    root.create(QStringLiteral("beta/welcome.txt"), 500, 'W');
    root.createDir(QStringLiteral("beta/shared"))->isShared = true;
    root.create(QStringLiteral("beta/shared/plan.txt"), 200, 'P');
    root.createDir(QStringLiteral("beta/deep"));
    root.createDir(QStringLiteral("beta/deep/a"));
    root.createDir(QStringLiteral("beta/deep/a/b"));
    root.createDir(QStringLiteral("beta/deep/a/b/c"));
    root.create(QStringLiteral("beta/deep/a/b/c/leaf.txt"), 50, 'Z');

    finishSeed(root, {});
    return root;
}

FakeServerProbe::FakeServerProbe(const QUuid &accountUuid, Report report, QObject *parent)
    : QObject(parent)
    , _report(std::move(report))
{
    _account.reset(new Account(accountUuid, QStringLiteral("admin"), QUrl(QStringLiteral("http://localhost/owncloud"))));
    _fakeAm = new FakeAM(seedTree(), nullptr);
    // owns the access manager
    _account->setCredentials(new FakeCredentials(_account.get(), _fakeAm, _account.get()));
    _account->setDavDisplayName(QStringLiteral("Probe Fake"));
    _account->setCapabilities({_account->url(), TestUtils::testCapabilities(CheckSums::Algorithm::SHA1)});

    // an edit based on an old etag is refused, as by a real server
    _fakeAm->setHonourIfMatch(true);
    _fakeAm->setOverride([this](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *outgoingData) {
        return serve(op, request, outgoingData);
    });

    _heartbeat.setTimerType(Qt::PreciseTimer);
    _heartbeat.setInterval(heartbeatInterval);
    connect(&_heartbeat, &QTimer::timeout, this, &FakeServerProbe::onHeartbeat);
    _sinceTick.start();
    _window.start();
    _heartbeat.start();
}

QNetworkReply *FakeServerProbe::serve(QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *outgoingData)
{
    const auto verb = requestVerb(op, request);
    const QString path = getFilePathFromUrl(request.url());
    FileInfo &root = _fakeAm->currentRemoteState();
    // FakeAM's own reply: an injected error for every verb (fail), or the 412 of an If-Match on an old etag
    if (path.isEmpty() || _fakeAm->errorPaths().contains(path)) {
        return nullptr;
    }
    const auto failure = _verbFailures.constFind(path);
    if (failure != _verbFailures.cend() && failure->first == verb) {
        return new FakeErrorReply(op, request, _fakeAm, failure->second);
    }
    // If-Match on an existing item with that etag ("*": any existing item)
    const auto ifMatchHolds = [&request](const FileInfo *existing) {
        const QString ifMatch = QString::fromUtf8(request.rawHeader("If-Match")).trimmed();
        return existing && (ifMatch == QLatin1String("*") || Utility::normalizeEtag(ifMatch) == Utility::normalizeEtag(QString::fromUtf8(existing->etag)));
    };

    // FakeDeleteReply ignores If-Match
    if (verb == QByteArrayLiteral("DELETE") && request.hasRawHeader("If-Match") && !ifMatchHolds(root.find(path))) {
        return new FakeErrorReply(op, request, _fakeAm, 412);
    }

    // the checksum of every download, as a server sends it (FakeGetReply sends none)
    if (verb == QByteArrayLiteral("GET") && !request.hasRawHeader("Range")) {
        const FileInfo *file = root.find(path);
        if (!file || file->isDir) {
            return nullptr;
        }
        auto *reply = new FakeGetReply(root, op, request, _fakeAm);
        reply->setRawHeader("OC-Checksum", "SHA1:" + contentSha1(file->contentSize, file->contentChar));
        return reply;
    }

    // a PUT: the SHA1 of the bytes it carried, the checksum of what will be served, and empty files
    if (verb == QByteArrayLiteral("PUT") && outgoingData) {
        const FileInfo *existing = root.find(path);
        if (request.hasRawHeader("If-Match") && !ifMatchHolds(existing)) {
            return nullptr;
        }
        const FileInfo *parent = root.find(parentOf(path));
        if (!parent || !parent->isDir || (existing && existing->isDir)) {
            // FakePutReply would assert: a 409 as from a server
            return new FakeErrorReply(op, request, _fakeAm, 409);
        }
        const QByteArray payload = outgoingData->readAll();
        // FakePutReply keeps the first byte and asserts on an empty payload
        auto *reply = new FakePutReply(root, op, request, payload.isEmpty() ? QByteArray(1, 'n') : payload, _fakeAm);
        FileInfo *file = root.find(path);
        if (payload.isEmpty()) {
            file->contentSize = 0;
            file->fileSize = 0;
        }
        file->checksums = "SHA1:" + contentSha1(file->contentSize, file->contentChar);
        _uploads.insert(file->fileId, QCryptographicHash::hash(payload, QCryptographicHash::Sha1).toHex());
        qCInfo(lcProbeFake) << "PUT" << path << payload.size() << "bytes";
        return reply;
    }
    return nullptr;
}

QByteArray FakeServerProbe::uploadedSha1(const FileInfo &file) const
{
    return _uploads.value(file.fileId);
}

FakeServerProbe::~FakeServerProbe()
{
    DomainController::setHostFactory({});
    DomainController::setSpaceServiceFactory({});
    // its controller shuts down when the account goes
    _account.reset();
}

Account *FakeServerProbe::account() const
{
    return _account.get();
}

FakeAM *FakeServerProbe::fakeAm() const
{
    return _fakeAm;
}

ProbeHost *FakeServerProbe::host() const
{
    return _host;
}

DomainController *FakeServerProbe::controller() const
{
    return _controller;
}

void FakeServerProbe::report(const QString &line) const
{
    _report(line);
}

void FakeServerProbe::start()
{
    QPointer<FakeServerProbe> guard(this);
    DomainController::setHostFactory([guard](const QString &controllerDomainId, QObject *parent) -> FileProviderHost * {
        if (!guard) {
            return nullptr;
        }
        FileProviderHost *inner = createHost();
        if (!inner) {
            return nullptr;
        }
        auto *host = new ProbeHost(
            inner, domainId(), controllerDomainId,
            [guard](const QString &line) {
                if (guard) {
                    guard->report(line);
                }
            },
            parent);
        guard->_host = host;
        connect(host, &ProbeHost::domainAdded, guard.data(), &FakeServerProbe::domainAdded);
        return host;
    });
    DomainController::setSpaceServiceFactory(
        [guard](Account *account, const SpaceRow &row, ItemStore *store, FileProviderHost *host, QObject *parent) -> SpaceService * {
            const QString key = keyForSpaceId(row.spaceId);
            auto *backend = new ProbeSpaceBackend(guard.data(), key, account, row, store, host, parent);
            if (guard) {
                guard->onBackendCreated(key, backend);
            }
            return backend;
        });

    _controller = DomainController::forAccount(_account.get());
    connect(_controller, &DomainController::spaceStateChanged, this, [this](const QString &spaceId, Vfs::BackendState state, const QString &message) {
        report(QStringLiteral("SPACE_STATE space=%1 state=%2 message=%3")
                   .arg(keyForSpaceId(spaceId), QString::fromLatin1(QMetaEnum::fromType<Vfs::BackendState>().valueToKey(static_cast<int>(state))), message));
    });

    for (const auto &key : spaceKeys()) {
        QUrl davUrl = _account->davUrl();
        davUrl.setPath(davUrl.path() + key);
        VfsSetupParams params(_account.get(), davUrl, nullptr);
        params.spaceId = spaceIdFor(key);
        params.folderId = spaceIdFor(key).toUtf8();
        params.folderDisplayName = displayNameFor(key);
        _controller->attachSpace(params, [guard, key](const QString &error, const QString &filesystemRoot) {
            if (!guard) {
                return;
            }
            if (!error.isEmpty()) {
                guard->report(QStringLiteral("ERROR attaching space=%1: %2").arg(key, error));
                return;
            }
            guard->report(QStringLiteral("ATTACHED space=%1 id=%2 path=%3").arg(key, spaceIdFor(key), filesystemRoot));
            guard->_attached.insert(key);
            guard->_paths.insert(key, filesystemRoot);
            if (guard->_existsOnAttach == key) {
                // before the main thread returns to its event loop: the system has listed nothing through this probe yet
                guard->reportExists(key, QStringLiteral("attach"));
            }
            guard->checkReady();
        });
    }
}

void FakeServerProbe::setExistsOnAttach(const QString &spaceKey)
{
    _existsOnAttach = spaceKey;
}

void FakeServerProbe::onBackendCreated(const QString &spaceKey, ProbeSpaceBackend *backend)
{
    _backends.insert(spaceKey, backend);
    connect(backend, &SpaceService::scanFinished, this, [this, spaceKey, backend](const Error &error) {
        backend->onPassFinished();
        report(QStringLiteral("SCAN_DONE space=%1 n=%2 error=%3").arg(spaceKey).arg(backend->finishedPasses()).arg(errorName(error)));
    });
}

void FakeServerProbe::onSpaceStarted(const QString &spaceKey, bool ok)
{
    if (ok) {
        _started.insert(spaceKey);
        checkReady();
    }
}

void FakeServerProbe::checkReady()
{
    if (_ready) {
        return;
    }
    for (const auto &key : spaceKeys()) {
        if (!_attached.contains(key) || !_started.contains(key)) {
            return;
        }
    }
    _ready = true;
    report(QStringLiteral("READY"));
}

void FakeServerProbe::onHeartbeat()
{
    const qint64 gap = _sinceTick.restart();
    ++_ticks;
    _maxGapMs = std::max(_maxGapMs, gap);
    if (gap >= stallWarningMs) {
        qCWarning(lcProbeFake) << "The main thread stalled for" << gap << "ms";
    }
}

// Commands

void FakeServerProbe::commandError(const QString &verb, const QString &reason) const
{
    report(QStringLiteral("ERROR command %1: %2").arg(verb, reason));
}

bool FakeServerProbe::target(const QString &verb, const QStringList &args, int index, Target *out) const
{
    if (args.size() <= index + 1) {
        commandError(verb, QStringLiteral("expected <space> <path>"));
        return false;
    }
    const QString key = args.at(index).toLower();
    if (!spaceKeys().contains(key)) {
        commandError(verb, QStringLiteral("no Space %1 (%2)").arg(args.at(index), spaceKeys().join(QLatin1Char('|'))));
        return false;
    }
    QString path = args.at(index + 1);
    while (path.startsWith(QLatin1Char('/'))) {
        path.remove(0, 1);
    }
    while (path.endsWith(QLatin1Char('/'))) {
        path.chop(1);
    }
    if (!validRelativePath(path)) {
        commandError(verb, QStringLiteral("not a Space-relative path: %1").arg(args.at(index + 1)));
        return false;
    }
    *out = {key, path, key + QLatin1Char('/') + path};
    return true;
}

QStringList FakeServerProbe::spacesArg(const QString &verb, const QStringList &args) const
{
    if (args.isEmpty()) {
        return spaceKeys();
    }
    const QString key = args.first().toLower();
    if (args.size() > 1 || !spaceKeys().contains(key)) {
        commandError(verb, QStringLiteral("expected [%1]").arg(spaceKeys().join(QLatin1Char('|'))));
        return {};
    }
    return {key};
}

void FakeServerProbe::handleCommand(const QString &line)
{
    static const QRegularExpression whitespace(QStringLiteral("\\s+"));
    const QStringList parts = line.split(whitespace, Qt::SkipEmptyParts);
    if (parts.isEmpty()) {
        return;
    }
    const QString verb = parts.first().toLower();
    const QStringList args = parts.mid(1);
    qCInfo(lcProbeFake) << "Command:" << line;

    if (verb == QLatin1String("add")) {
        add(args);
    } else if (verb == QLatin1String("edit")) {
        edit(args);
    } else if (verb == QLatin1String("rename")) {
        rename(args);
    } else if (verb == QLatin1String("move")) {
        move(args);
    } else if (verb == QLatin1String("delete")) {
        remove(args);
    } else if (verb == QLatin1String("scan")) {
        scan(args);
    } else if (verb == QLatin1String("offline") || verb == QLatin1String("online") || verb == QLatin1String("signout") || verb == QLatin1String("pause")) {
        setHostState(verb, args);
    } else if (verb == QLatin1String("info")) {
        info(args);
    } else if (verb == QLatin1String("list")) {
        list(args);
    } else if (verb == QLatin1String("withheld")) {
        withheld(args);
    } else if (verb == QLatin1String("stall")) {
        stall();
    } else if (verb == QLatin1String("fail")) {
        fail(args);
    } else if (verb == QLatin1String("hold")) {
        hold(args);
    } else if (verb == QLatin1String("evict")) {
        evict(args);
    } else if (verb == QLatin1String("download")) {
        download(args);
    } else if (verb == QLatin1String("pin") || verb == QLatin1String("unpin")) {
        pinAction(verb, args);
    } else if (verb == QLatin1String("materialized")) {
        materialized(args);
    } else if (verb == QLatin1String("exists")) {
        exists(args);
    } else if (verb == QLatin1String("quit")) {
        report(QStringLiteral("BYE"));
        Q_EMIT quitRequested();
    } else {
        commandError(verb,
            QStringLiteral("unknown command (add, edit, rename, move, delete, scan, offline, online, signout, pause, info, list, withheld, stall, "
                           "fail, hold, evict, download, pin, unpin, materialized, exists, quit)"));
    }
}

void FakeServerProbe::add(const QStringList &args)
{
    const QString verb = QStringLiteral("add");
    Target t;
    if (!target(verb, args, 0, &t)) {
        return;
    }
    const bool isDir = args.at(1).endsWith(QLatin1Char('/'));
    quint64 size = 16;
    char c = 'n';
    if (args.size() > 2) {
        bool ok = false;
        size = args.at(2).toULongLong(&ok);
        if (!ok || size > maxFileSize || isDir) {
            commandError(verb, isDir ? QStringLiteral("a directory has no size") : QStringLiteral("not a size of at most %1 bytes: %2").arg(maxFileSize).arg(args.at(2)));
            return;
        }
    }
    if (args.size() > 3) {
        c = args.at(3).toLatin1().at(0);
    }
    if (args.size() > 4) {
        commandError(verb, QStringLiteral("expected <space> <path> [<size> [<char>]]"));
        return;
    }
    FileInfo &root = _fakeAm->currentRemoteState();
    const FileInfo *parent = root.find(parentOf(t.fullPath));
    if (!parent || !parent->isDir) {
        commandError(verb, QStringLiteral("no directory %1/%2").arg(t.key, parentOf(t.path)));
        return;
    }
    if (root.find(t.fullPath)) {
        commandError(verb, QStringLiteral("%1 exists").arg(t.fullPath));
        return;
    }
    FileInfo *created = isDir ? root.createDir(t.fullPath) : root.create(t.fullPath, size, c);
    created->setLastModified(QDateTime::currentDateTimeUtc());
    if (!isDir) {
        created->checksums = "SHA1:" + contentSha1(size, c);
    }
    report(QStringLiteral("CHANGED add %1%2").arg(t.fullPath, isDir ? QStringLiteral("/") : QString()));
}

void FakeServerProbe::edit(const QStringList &args)
{
    const QString verb = QStringLiteral("edit");
    Target t;
    if (!target(verb, args, 0, &t)) {
        return;
    }
    FileInfo &root = _fakeAm->currentRemoteState();
    const FileInfo *existing = root.find(t.fullPath);
    if (!existing || existing->isDir) {
        commandError(verb, QStringLiteral("no file %1").arg(t.fullPath));
        return;
    }
    quint64 size = existing->contentSize + 1;
    char c = nextLetter(existing->contentChar);
    if (args.size() > 2) {
        bool ok = false;
        size = args.at(2).toULongLong(&ok);
        if (!ok || size > maxFileSize) {
            commandError(verb, QStringLiteral("not a size of at most %1 bytes: %2").arg(maxFileSize).arg(args.at(2)));
            return;
        }
    }
    if (args.size() > 3) {
        c = args.at(3).toLatin1().at(0);
    }
    if (args.size() > 4) {
        commandError(verb, QStringLiteral("expected <space> <path> [<size> [<char>]]"));
        return;
    }
    // new etags for the file and its parents
    root.setContents(t.fullPath, size, c);
    FileInfo *file = root.find(t.fullPath);
    _uploads.remove(file->fileId);
    file->setLastModified(QDateTime::currentDateTimeUtc());
    file->checksums = "SHA1:" + contentSha1(size, c);
    report(QStringLiteral("CHANGED edit %1").arg(t.fullPath));
}

void FakeServerProbe::rename(const QStringList &args)
{
    const QString verb = QStringLiteral("rename");
    Target t;
    if (!target(verb, args, 0, &t)) {
        return;
    }
    if (args.size() != 3) {
        commandError(verb, QStringLiteral("expected <space> <path> <new name>"));
        return;
    }
    const QString newName = args.at(2);
    if (!validRelativePath(newName) || newName.contains(QLatin1Char('/'))) {
        commandError(verb, QStringLiteral("not a file name: %1").arg(newName));
        return;
    }
    FileInfo &root = _fakeAm->currentRemoteState();
    if (!root.find(t.fullPath)) {
        commandError(verb, QStringLiteral("no %1").arg(t.fullPath));
        return;
    }
    const QString parent = parentOf(t.fullPath);
    const QString destination = parent + QLatin1Char('/') + newName;
    if (root.find(destination)) {
        commandError(verb, QStringLiteral("%1 exists").arg(destination));
        return;
    }
    root.rename(t.fullPath, destination);
    report(QStringLiteral("CHANGED rename %1 %2").arg(t.fullPath, destination));
}

void FakeServerProbe::move(const QStringList &args)
{
    const QString verb = QStringLiteral("move");
    Target t;
    if (!target(verb, args, 0, &t)) {
        return;
    }
    if (args.size() != 3) {
        commandError(verb, QStringLiteral("expected <space> <path> <dir>"));
        return;
    }
    QString dir = args.at(2);
    while (dir.startsWith(QLatin1Char('/'))) {
        dir.remove(0, 1);
    }
    while (dir.endsWith(QLatin1Char('/'))) {
        dir.chop(1);
    }
    if (!dir.isEmpty() && !validRelativePath(dir)) {
        commandError(verb, QStringLiteral("not a Space-relative directory: %1").arg(args.at(2)));
        return;
    }
    const QString dirFull = dir.isEmpty() ? t.key : t.key + QLatin1Char('/') + dir;
    FileInfo &root = _fakeAm->currentRemoteState();
    if (!root.find(t.fullPath)) {
        commandError(verb, QStringLiteral("no %1").arg(t.fullPath));
        return;
    }
    const FileInfo *destinationDir = root.find(dirFull);
    if (!destinationDir || !destinationDir->isDir) {
        commandError(verb, QStringLiteral("no directory %1").arg(dirFull));
        return;
    }
    if (dirFull == t.fullPath || dirFull.startsWith(t.fullPath + QLatin1Char('/'))) {
        commandError(verb, QStringLiteral("%1 is inside %2").arg(dirFull, t.fullPath));
        return;
    }
    const QString destination = dirFull + QLatin1Char('/') + nameOf(t.fullPath);
    if (root.find(destination)) {
        commandError(verb, QStringLiteral("%1 exists").arg(destination));
        return;
    }
    root.rename(t.fullPath, destination);
    report(QStringLiteral("CHANGED move %1 %2").arg(t.fullPath, destination));
}

void FakeServerProbe::remove(const QStringList &args)
{
    const QString verb = QStringLiteral("delete");
    Target t;
    if (!target(verb, args, 0, &t)) {
        return;
    }
    if (args.size() != 2) {
        commandError(verb, QStringLiteral("expected <space> <path>"));
        return;
    }
    FileInfo &root = _fakeAm->currentRemoteState();
    if (!root.find(t.fullPath)) {
        commandError(verb, QStringLiteral("no %1").arg(t.fullPath));
        return;
    }
    root.remove(t.fullPath);
    report(QStringLiteral("CHANGED delete %1").arg(t.fullPath));
}

void FakeServerProbe::scan(const QStringList &args)
{
    const QString verb = QStringLiteral("scan");
    for (const auto &key : spacesArg(verb, args)) {
        const QPointer<ProbeSpaceBackend> backend = _backends.value(key);
        if (!backend) {
            commandError(verb, QStringLiteral("Space %1 has no backend").arg(key));
            continue;
        }
        report(QStringLiteral("SCAN_REQUESTED space=%1 wait_for=%2").arg(key).arg(backend->passForRequestNow()));
        backend->requestScan();
    }
}

void FakeServerProbe::setHostState(const QString &verb, const QStringList &args)
{
    if (!_controller) {
        commandError(verb, QStringLiteral("not started"));
        return;
    }
    const auto state = verb == QLatin1String("online") ? Vfs::HostState::Online
        : verb == QLatin1String("signout")             ? Vfs::HostState::SignedOut
        : verb == QLatin1String("pause")               ? Vfs::HostState::Paused
                                                       : Vfs::HostState::Offline;
    for (const auto &key : spacesArg(verb, args)) {
        // the reply first: going online makes the host report its reconnection
        report(QStringLiteral("HOST_STATE space=%1 state=%2").arg(key, QString::fromLatin1(QMetaEnum::fromType<Vfs::HostState>().valueToKey(static_cast<int>(state)))));
        _controller->setHostState(spaceIdFor(key), state);
    }
}

void FakeServerProbe::info(const QStringList &args)
{
    const QString verb = QStringLiteral("info");
    Target t;
    if (!target(verb, args, 0, &t)) {
        return;
    }
    const FileInfo *item = _fakeAm->currentRemoteState().find(t.fullPath);
    if (!item) {
        commandError(verb, QStringLiteral("no %1").arg(t.fullPath));
        return;
    }
    const QByteArray uploaded = uploadedSha1(*item);
    report(QStringLiteral("INFO space=%1 path=%2 type=%3 size=%4 sha1=%5 id=%6 etag=%7")
               .arg(t.key, t.path, item->isDir ? QStringLiteral("dir") : QStringLiteral("file"))
               .arg(item->isDir ? 0 : item->contentSize)
               .arg(item->isDir ? QStringLiteral("-") : QString::fromLatin1(contentSha1(item->contentSize, item->contentChar)),
                   QString::fromUtf8(item->fileId), QString::fromUtf8(item->etag))
        + (uploaded.isEmpty() ? QString() : QStringLiteral(" uploaded=") + QString::fromLatin1(uploaded)));
}

void FakeServerProbe::list(const QStringList &args)
{
    const QString verb = QStringLiteral("list");
    if (args.isEmpty() || args.size() > 2) {
        commandError(verb, QStringLiteral("expected <space> [<dir>]"));
        return;
    }
    Target t;
    if (args.size() == 2 && args.at(1) != QLatin1String("/")) {
        if (!target(verb, args, 0, &t)) {
            return;
        }
    } else {
        const QString key = args.first().toLower();
        if (!spaceKeys().contains(key)) {
            commandError(verb, QStringLiteral("no Space %1 (%2)").arg(args.first(), spaceKeys().join(QLatin1Char('|'))));
            return;
        }
        t = {key, QString(), key};
    }
    const FileInfo *dir = _fakeAm->currentRemoteState().find(t.fullPath);
    if (!dir || !dir->isDir) {
        commandError(verb, QStringLiteral("no directory %1").arg(t.fullPath));
        return;
    }
    QStringList entries;
    // QMap: sorted by name
    for (const auto &child : dir->children) {
        const QByteArray uploaded = uploadedSha1(child);
        entries << QStringLiteral("%1/%2/%3/%4/%5/%6")
                       .arg(child.isDir ? QStringLiteral("d") : QStringLiteral("f"))
                       .arg(child.isDir ? 0 : child.contentSize)
                       .arg(child.isDir ? QStringLiteral("-") : QString::fromLatin1(contentSha1(child.contentSize, child.contentChar)),
                           uploaded.isEmpty() ? QStringLiteral("-") : QString::fromLatin1(uploaded), QString::fromUtf8(child.fileId), child.name);
    }
    report(QStringLiteral("LIST space=%1 path=%2 count=%3 entries=%4")
               .arg(t.key, t.path.isEmpty() ? QStringLiteral("/") : t.path)
               .arg(entries.size())
               .arg(entries.join(QLatin1Char('|'))));
}

void FakeServerProbe::withheld(const QStringList &args)
{
    const QString verb = QStringLiteral("withheld");
    for (const auto &key : spacesArg(verb, args)) {
        const QPointer<ProbeSpaceBackend> backend = _backends.value(key);
        if (!backend) {
            commandError(verb, QStringLiteral("Space %1 has no backend").arg(key));
            continue;
        }
        const QStringList names = backend->withheldNames();
        report(QStringLiteral("WITHHELD space=%1 count=%2 names=%3").arg(key).arg(names.size()).arg(names.join(QLatin1Char('|'))));
    }
}

void FakeServerProbe::exists(const QStringList &args)
{
    const QString verb = QStringLiteral("exists");
    if (args.isEmpty()) {
        // one Space a command: each may stall
        commandError(verb, QStringLiteral("expected %1").arg(spaceKeys().join(QLatin1Char('|'))));
        return;
    }
    for (const auto &key : spacesArg(verb, args)) {
        if (!_paths.contains(key)) {
            commandError(verb, QStringLiteral("Space %1 is not attached").arg(key));
            continue;
        }
        reportExists(key, QStringLiteral("command"));
    }
}

void FakeServerProbe::reportExists(const QString &spaceKey, const QString &when)
{
    const QString path = _paths.value(spaceKey);
    QElapsedTimer timer;
    timer.start();
    // on purpose on the main thread, which the extension's requests need too
    const bool found = QFileInfo::exists(path);
    const qint64 ms = timer.elapsed();
    qCInfo(lcProbeFake) << "QFileInfo::exists" << path << "on the main thread took" << ms << "ms (" << when << ")";
    report(QStringLiteral("EXISTS space=%1 exists=%2 ms=%3 when=%4 path=%5").arg(spaceKey).arg(found ? 1 : 0).arg(ms).arg(when, path));
}

void FakeServerProbe::stall()
{
    // the gap since the last tick counts too: the command itself may arrive after a stall
    const qint64 maxGap = std::max(_maxGapMs, _sinceTick.elapsed());
    report(QStringLiteral("STALL max_gap_ms=%1 window_ms=%2 ticks=%3").arg(maxGap).arg(_window.elapsed()).arg(_ticks));
    _maxGapMs = 0;
    _ticks = 0;
    _window.restart();
    // the gap just reported must not count again in the next window
    _sinceTick.restart();
}

void FakeServerProbe::fail(const QStringList &args)
{
    const QString verb = QStringLiteral("fail");
    Target t;
    if (!target(verb, args, 0, &t)) {
        return;
    }
    if (args.size() != 3 && args.size() != 4) {
        commandError(verb, QStringLiteral("expected <space> <path> <status|off> [<verb>]"));
        return;
    }
    static const QRegularExpression httpVerb(QStringLiteral("^[A-Za-z]+$"));
    const QByteArray only = args.size() == 4 ? args.at(3).toUpper().toLatin1() : QByteArray();
    if (args.size() == 4 && !httpVerb.match(args.at(3)).hasMatch()) {
        commandError(verb, QStringLiteral("not an HTTP verb: %1").arg(args.at(3)));
        return;
    }
    if (args.at(2).toLower() == QLatin1String("off")) {
        _fakeAm->errorPaths().remove(t.fullPath);
        _verbFailures.remove(t.fullPath);
        report(QStringLiteral("FAIL space=%1 path=%2 status=off verb=*").arg(t.key, t.path));
        return;
    }
    bool ok = false;
    const int status = args.at(2).toInt(&ok);
    if (!ok || status < 400 || status > 599) {
        commandError(verb, QStringLiteral("not an HTTP error status: %1").arg(args.at(2)));
        return;
    }
    if (only.isEmpty()) {
        _verbFailures.remove(t.fullPath);
        _fakeAm->errorPaths().insert(t.fullPath, status);
    } else {
        _fakeAm->errorPaths().remove(t.fullPath);
        _verbFailures.insert(t.fullPath, {only, status});
    }
    report(QStringLiteral("FAIL space=%1 path=%2 status=%3 verb=%4")
               .arg(t.key, t.path)
               .arg(status)
               .arg(only.isEmpty() ? QStringLiteral("*") : QString::fromLatin1(only)));
}

void FakeServerProbe::hold(const QStringList &args)
{
    const QString verb = QStringLiteral("hold");
    static const QStringList calls = {QStringLiteral("create"), QStringLiteral("modify"), QStringLiteral("delete")};
    bool ok = false;
    const qint64 ms = args.size() == 2 ? args.at(1).toLongLong(&ok) : -1;
    if (args.size() != 2 || !calls.contains(args.first().toLower()) || !ok || ms < 0 || ms > maxHold.count()) {
        commandError(verb, QStringLiteral("expected <%1> <ms> (0 to %2)").arg(calls.join(QLatin1Char('|'))).arg(maxHold.count()));
        return;
    }
    if (!_host) {
        commandError(verb, QStringLiteral("not started"));
        return;
    }
    const QString call = args.first().toLower();
    _host->recordingBackend()->setHold(call, std::chrono::milliseconds(ms));
    report(QStringLiteral("HOLD call=%1 ms=%2").arg(call).arg(ms));
}

QString FakeServerProbe::storedId(const QString &verb, const Target &target) const
{
    if (!_controller) {
        commandError(verb, QStringLiteral("not started"));
        return {};
    }
    ItemStore *store = _controller->store();
    const auto space = store->space(spaceIdFor(target.key));
    if (!space || space->rootItemId.isEmpty()) {
        commandError(verb, QStringLiteral("Space %1 is not started").arg(target.key));
        return {};
    }
    QString id = space->rootItemId;
    for (const auto &name : target.path.split(QLatin1Char('/'))) {
        const auto child = store->childByName(id, name);
        if (!child) {
            commandError(verb, QStringLiteral("%1 is not in the item store (list its directory first)").arg(target.fullPath));
            return {};
        }
        id = child->id;
    }
    return id;
}

void FakeServerProbe::evict(const QStringList &args)
{
    const QString verb = QStringLiteral("evict");
    Target t;
    if (!target(verb, args, 0, &t)) {
        return;
    }
    if (args.size() != 2) {
        commandError(verb, QStringLiteral("expected <space> <path>"));
        return;
    }
    const QString id = storedId(verb, t);
    if (id.isEmpty()) {
        return;
    }
    if (!_host) {
        commandError(verb, QStringLiteral("no domain"));
        return;
    }
    QPointer<FakeServerProbe> guard(this);
    _host->evictItem(id, [guard, t, id](const Error &error) {
        if (guard) {
            guard->report(QStringLiteral("EVICT space=%1 path=%2 id=%3 error=%4 message=%5").arg(t.key, t.path, id, errorName(error), error.message));
        }
    });
}

void FakeServerProbe::download(const QStringList &args)
{
    const QString verb = QStringLiteral("download");
    Target t;
    if (!target(verb, args, 0, &t)) {
        return;
    }
    if (args.size() != 2) {
        commandError(verb, QStringLiteral("expected <space> <path>"));
        return;
    }
    const QString id = storedId(verb, t);
    if (id.isEmpty()) {
        return;
    }
    if (!_host) {
        commandError(verb, QStringLiteral("no domain"));
        return;
    }
    report(QStringLiteral("DOWNLOAD space=%1 path=%2 id=%3").arg(t.key, t.path, id));
    _host->requestDownload(id);
}

void FakeServerProbe::pinAction(const QString &verb, const QStringList &args)
{
    Target t;
    if (!target(verb, args, 0, &t)) {
        return;
    }
    if (args.size() != 2) {
        commandError(verb, QStringLiteral("expected <space> <path>"));
        return;
    }
    const QString id = storedId(verb, t);
    if (id.isEmpty()) {
        return;
    }
    const QString action = verb == QLatin1String("pin") ? pinActionId() : unpinActionId();
    QPointer<FakeServerProbe> guard(this);
    _controller->performAction(action, {id}, [guard, verb, t, id](const Error &error) {
        if (guard) {
            guard->report(QStringLiteral("%1 space=%2 path=%3 id=%4 error=%5 message=%6").arg(verb.toUpper(), t.key, t.path, id, errorName(error), error.message));
        }
    });
}

void FakeServerProbe::materialized(const QStringList &args)
{
    const QString verb = QStringLiteral("materialized");
    const QStringList keys = spacesArg(verb, args);
    if (keys.isEmpty()) {
        return;
    }
    if (!_controller) {
        commandError(verb, QStringLiteral("not started"));
        return;
    }
    ItemStore *store = _controller->store();
    for (const auto &key : keys) {
        const auto space = store->space(spaceIdFor(key));
        QStringList paths;
        if (space && !space->rootItemId.isEmpty()) {
            for (const auto &id : store->materializedDescendants(space->rootItemId)) {
                const QString path = store->relativePath(id).value_or(id);
                paths << (path.isEmpty() ? QStringLiteral("/") : path);
            }
        }
        paths.sort();
        report(QStringLiteral("MATERIALIZED_SET space=%1 count=%2 paths=%3").arg(key).arg(paths.size()).arg(paths.join(QLatin1Char('|'))));
    }
}
