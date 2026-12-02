// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "fakeserverprobe.h"

#include "domaincontroller.h"
#include "fileproviderhost.h"
#include "probehost.h"
#include "remotechangescanner.h"
#include "spacebackend.h"

#include "account.h"
#include "common/checksumalgorithms.h"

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

    // the checksum of every download, as a server sends it (FakeGetReply sends none)
    _fakeAm->setOverride([am = _fakeAm](QNetworkAccessManager::Operation op, const QNetworkRequest &request, QIODevice *) -> QNetworkReply * {
        const auto verb = request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
        if ((op != QNetworkAccessManager::GetOperation && verb != QByteArrayLiteral("GET")) || request.hasRawHeader("Range")) {
            return nullptr;
        }
        const QString path = getFilePathFromUrl(request.url());
        const FileInfo *file = path.isEmpty() ? nullptr : am->currentRemoteState().find(path);
        if (!file || file->isDir) {
            return nullptr;
        }
        auto *reply = new FakeGetReply(am->currentRemoteState(), op, request, am);
        reply->setRawHeader("OC-Checksum", "SHA1:" + contentSha1(file->contentSize, file->contentChar));
        return reply;
    });

    _heartbeat.setTimerType(Qt::PreciseTimer);
    _heartbeat.setInterval(heartbeatInterval);
    connect(&_heartbeat, &QTimer::timeout, this, &FakeServerProbe::onHeartbeat);
    _sinceTick.start();
    _window.start();
    _heartbeat.start();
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
            guard->checkReady();
        });
    }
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
    } else if (verb == QLatin1String("offline") || verb == QLatin1String("online")) {
        setHostState(verb, args);
    } else if (verb == QLatin1String("info")) {
        info(args);
    } else if (verb == QLatin1String("withheld")) {
        withheld(args);
    } else if (verb == QLatin1String("stall")) {
        stall();
    } else if (verb == QLatin1String("quit")) {
        report(QStringLiteral("BYE"));
        Q_EMIT quitRequested();
    } else {
        commandError(verb, QStringLiteral("unknown command (add, edit, rename, move, delete, scan, offline, online, info, withheld, stall, quit)"));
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
    const auto state = verb == QLatin1String("online") ? Vfs::HostState::Online : Vfs::HostState::Offline;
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
    report(QStringLiteral("INFO space=%1 path=%2 type=%3 size=%4 sha1=%5 id=%6 etag=%7")
               .arg(t.key, t.path, item->isDir ? QStringLiteral("dir") : QStringLiteral("file"))
               .arg(item->isDir ? 0 : item->contentSize)
               .arg(item->isDir ? QStringLiteral("-") : QString::fromLatin1(contentSha1(item->contentSize, item->contentChar)),
                   QString::fromUtf8(item->fileId), QString::fromUtf8(item->etag)));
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
