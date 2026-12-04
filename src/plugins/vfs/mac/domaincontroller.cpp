// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "domaincontroller.h"

#include "conflictpolicy.h"
#include "fileproviderhost.h"
#include "itemconversion.h"
#include "spacebackend.h"

#include "account.h"
#include "common/fileproviderpreserveddata.h"
#include "configfile.h"
#include "csync_exclude.h"
#include "common/version.h"
#include "libsync/graphapi/space.h"
#include "libsync/graphapi/spacesmanager.h"
#include "theme.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <limits>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include <CoreFoundation/CoreFoundation.h>

using namespace OCC;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcFpDomain, "plugins.vfs.mac.domain", QtInfoMsg)

namespace {

QHash<QUuid, DomainController *> &registry()
{
    static QHash<QUuid, DomainController *> controllers;
    return controllers;
}

SpaceServiceFactory &spaceServiceFactory()
{
    static SpaceServiceFactory factory;
    return factory;
}

DomainController::HostFactory &hostFactory()
{
    static DomainController::HostFactory factory;
    return factory;
}

DomainController::LocalCheckHook &localCheckHook()
{
    static DomainController::LocalCheckHook hook;
    return hook;
}

DomainController::LocalCheckDoneHook &localCheckDoneHook()
{
    static DomainController::LocalCheckDoneHook hook;
    return hook;
}

/// The st_flags bit of a dataless item: never downloaded, entering it makes the system list it.
constexpr quint32 defaultDatalessFlag =
#ifdef SF_DATALESS
    SF_DATALESS;
#else
    0;
#endif

quint32 &datalessFlag()
{
    static quint32 flag = defaultDatalessFlag;
    return flag;
}

/** createFileProviderHost(), unless the app can't have a File Provider domain.
 *
 * The system finds the extension through the app bundle that adds the domain; a process
 * without the extension in its bundle (the unit tests) gets no real host, so it never
 * calls NSFileProviderManager.
 */
FileProviderHost *defaultHost(const QString &domainId, QObject *parent)
{
#ifdef OC_FP_LOOPBACK_HOST
    if (!qEnvironmentVariableIsEmpty("OWNCLOUD_FILEPROVIDER_TEST_ROOT")) {
        qCWarning(lcFpDomain) << "OWNCLOUD_FILEPROVIDER_TEST_ROOT is set: domain" << domainId << "is a plain directory, not a File Provider domain";
        return createFileProviderHost(domainId, parent);
    }
#endif
    const QString extension = QCoreApplication::applicationDirPath() + QStringLiteral("/../PlugIns/FileProviderExt.appex");
    if (!QFileInfo(extension).isDir()) {
        qCWarning(lcFpDomain) << "No File Provider extension at" << QDir::cleanPath(extension);
        return nullptr;
    }
    return createFileProviderHost(domainId, parent);
}

/// "<davDisplayName> – <url host>", with '/' and ':' replaced.
QString domainDisplayName(Account *account)
{
    const QString host = account->url().host();
    const QString user = account->davDisplayName();
    QString name = user.isEmpty() ? host : user + QLatin1Char(' ') + QChar(0x2013) + QLatin1Char(' ') + host;
    name.replace(QLatin1Char('/'), QLatin1Char('-'));
    name.replace(QLatin1Char(':'), QLatin1Char('-'));
    return name;
}

void closeDescriptor(int fd)
{
    if (fd >= 0) {
        ::close(fd);
    }
}

Error makeError(ErrorCode code, const QString &message)
{
    return {code, message, {}};
}

/// The directory at path is a package (a bundle, or of a type declared as one: Keynote, Pages, RTFD...), from metadata only.
bool isPackage(const QString &path)
{
    const QByteArray encoded = QFile::encodeName(path);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, reinterpret_cast<const UInt8 *>(encoded.constData()), encoded.size(), true);
    if (!url) {
        return false;
    }
    bool package = false;
    CFBooleanRef value = nullptr;
    if (CFURLCopyResourcePropertyForKey(url, kCFURLIsPackageKey, &value, nullptr) && value) {
        package = CFBooleanGetValue(value);
        CFRelease(value);
    }
    CFRelease(url);
    return package;
}

/// The names in the folder at path ("." and ".." left out); false, with the error, when it can't be opened or read to the end.
bool folderNames(const QString &path, QStringList *names, QString *error)
{
    DIR *dir = ::opendir(QFile::encodeName(path).constData());
    if (!dir) {
        *error = QString::fromLocal8Bit(std::strerror(errno));
        return false;
    }
    while (true) {
        errno = 0;
        const dirent *entry = ::readdir(dir);
        if (!entry) {
            const int readError = errno;
            ::closedir(dir);
            if (readError != 0) {
                *error = QString::fromLocal8Bit(std::strerror(readError));
                return false;
            }
            return true;
        }
        const char *name = entry->d_name;
        if (std::strcmp(name, ".") != 0 && std::strcmp(name, "..") != 0) {
            names->append(QFile::decodeName(name));
        }
    }
}

/** Why the folder at root (ending with '/') holds something the backend never had, or can't be checked; empty when nothing
 * (see DomainController's "Removing a Space" (b)).
 *
 * Runs on a worker thread, never on the main thread: looking a name up in a folder of the domain the system hasn't listed makes it
 * ask the extension, which asks the app on its main thread. Metadata only (lstat, the package flag): no file is read, no link
 * followed and no dataless folder entered (dataless: the st_flags bit, SF_DATALESS), so that nothing is downloaded; a dataless
 * root holds nothing that was made here, nor does a root that isn't there (ENOENT, ENOTDIR). Anything that can't be looked at
 * (another error of the root's lstat, a root that is no folder, a folder that can't be opened or read, an entry whose lstat
 * fails other than with ENOENT) is a reason: what can't be checked may hold something only this computer has. rootErrno, when
 * not 0, stands in for the error of the root's lstat (DomainController::setLocalCheckHook()).
 */
QString localOnlyContentAt(const QString &root, const ExcludedFiles &excludes, int limit, quint32 dataless, int rootErrno)
{
    struct stat rootInfo = {};
    const int rootStatus = rootErrno ? -1 : ::lstat(QFile::encodeName(root.endsWith(QLatin1Char('/')) ? root.chopped(1) : root).constData(), &rootInfo);
    if (rootStatus != 0) {
        const int error = rootErrno ? rootErrno : errno;
        if (error == ENOENT || error == ENOTDIR) {
            // not there: nothing was made in it
            return {};
        }
        return QStringLiteral("a Space folder that can't be looked at (%1)").arg(QString::fromLocal8Bit(std::strerror(error)));
    }
    if (!S_ISDIR(rootInfo.st_mode)) {
        return QStringLiteral("a Space folder that is no folder");
    }
    if (rootInfo.st_flags & dataless) {
        // never opened: nothing in it was made here (entering it would make the system list it)
        return {};
    }
    int entries = 0;
    QStringList folders{QString()};
    while (!folders.isEmpty()) {
        const QString folder = folders.takeLast();
        // names only, then lstat: no file is read, no link followed
        QStringList names;
        QString error;
        if (!folderNames(root + folder, &names, &error)) {
            return QStringLiteral("the folder %1, which can't be read (%2)").arg(folder.isEmpty() ? QStringLiteral("/") : folder, error);
        }
        for (const auto &name : std::as_const(names)) {
            if (++entries > limit) {
                return QStringLiteral("more than %1 local entries to check").arg(limit);
            }
            const QString relPath = folder.isEmpty() ? name : folder + QLatin1Char('/') + name;
            const QString path = root + relPath;
            struct stat info = {};
            if (::lstat(QFile::encodeName(path).constData(), &info) != 0) {
                if (errno == ENOENT) {
                    // gone since it was listed
                    continue;
                }
                return QStringLiteral("%1, which can't be looked at (%2)").arg(relPath, QString::fromLocal8Bit(std::strerror(errno)));
            }
            if (S_ISLNK(info.st_mode)) {
                return QStringLiteral("the symbolic link %1").arg(relPath);
            }
            const bool isDir = S_ISDIR(info.st_mode);
            if (name == QLatin1String(".DS_Store")) {
                // Finder's own, of no worth: it never goes to the server, and losing it loses nothing
                continue;
            }
            if (ConflictPolicy::isExcludedName(excludes, relPath, isDir)) {
                return QStringLiteral("the excluded name %1").arg(relPath);
            }
            if (!isDir) {
                continue;
            }
            if (isPackage(path)) {
                return QStringLiteral("the package %1").arg(relPath);
            }
            if (info.st_flags & dataless) {
                // never downloaded: nothing in it was made here (entering it would download its listing)
                continue;
            }
            folders.append(relPath);
        }
    }
    return {};
}

/// NoSuchItem naming missingId as the item that does not exist.
Error noSuchItem(const QString &missingId)
{
    return {ErrorCode::NoSuchItem, DomainController::tr("No such item"), {}, missingId};
}

} // namespace

DomainController::DomainController(Account *account)
    : QObject(nullptr)
    , _account(account)
    , _accountUuid(account->uuid())
    , _domainId(account->uuid().toString(QUuid::WithoutBraces))
    , _startRetryTimer(new QTimer(this))
{
    _startRetryTimer->setSingleShot(true);
    _startRetryTimer->setInterval(defaultStartRetryInterval);
    connect(_startRetryTimer, &QTimer::timeout, this, &DomainController::retryStarts);
    if (auto *spaces = account->spacesManager()) {
        connect(spaces, &GraphApi::SpacesManager::spaceChanged, this, &DomainController::onSpaceChanged);
        // the server is heard from: a Space whose start() failed may start now
        connect(spaces, &GraphApi::SpacesManager::spaceAdded, this, [this](const QUuid &, GraphApi::Space *space) {
            if (space) {
                startSpace(space->id());
            }
        });
        connect(spaces, &GraphApi::SpacesManager::ready, this, &DomainController::onSpacesReady);
    }
    // nothing of the account may be used any more
    connect(account, &QObject::destroyed, this, [this] { shutdown(false); });
    if (auto *app = QCoreApplication::instance()) {
        connect(app, &QCoreApplication::aboutToQuit, this, [this] { shutdown(true); });
    }
}

DomainController::~DomainController()
{
    // the services and the host use the store and this backend: they go first
    qDeleteAll(findChildren<QObject *>(QString(), Qt::FindDirectChildrenOnly));
    auto &controllers = registry();
    const auto it = controllers.constFind(_accountUuid);
    if (it != controllers.cend() && it.value() == this) {
        controllers.erase(it);
    }
}

DomainController *DomainController::forAccount(Account *account)
{
    if (!account) {
        return nullptr;
    }
    auto &controller = registry()[account->uuid()];
    if (!controller) {
        controller = new DomainController(account);
    }
    return controller;
}

void DomainController::setSpaceServiceFactory(SpaceServiceFactory factory)
{
    spaceServiceFactory() = std::move(factory);
}

void DomainController::setHostFactory(HostFactory factory)
{
    hostFactory() = std::move(factory);
}

ItemStore *DomainController::store()
{
    return &_store;
}

FileProviderHost *DomainController::host()
{
    return _host;
}

std::chrono::milliseconds DomainController::drainTimeout() const
{
    return _drainTimeout;
}

void DomainController::setDrainTimeout(std::chrono::milliseconds timeout)
{
    _drainTimeout = std::max(timeout, std::chrono::milliseconds(1));
}

bool DomainController::resumeOrphanedRemovals(Account *account)
{
    if (!account) {
        return false;
    }
    const QStringList marked = ConfigFile::makeQSettings()
                                   .value(QStringLiteral("FileProvider/%1/removingSpaces").arg(account->uuid().toString(QUuid::WithoutBraces)))
                                   .toStringList();
    if (marked.isEmpty()) {
        return false;
    }
    DomainController *controller = forAccount(account);
    return controller->finishOrphanedRemovals();
}

bool DomainController::finishOrphanedRemovals()
{
    if (_shutDown || !_attached.isEmpty() || _current || !_queue.isEmpty() || _removingDomain) {
        // a folder runs this domain: it resumes the removals itself once the domain is set up
        return false;
    }
    if (!_storeOpen && QFileInfo::exists(accountDataDir(_accountUuid) + QStringLiteral("items.db"))) {
        if (const QString error = openStore(); !error.isEmpty()) {
            qCWarning(lcFpDomain) << "Could not finish the interrupted removals of domain" << _domainId << ":" << error;
            return false;
        }
    }
    QStringList stored;
    for (const auto &spaceId : spacesBeingRemoved()) {
        if (_storeOpen && _store.space(spaceId)) {
            stored << spaceId;
        } else {
            // its rows went, the mark stayed
            markBeingRemoved(spaceId, false);
        }
    }
    if (stored.isEmpty()) {
        // nothing left to do: an unused controller goes again
        if (noSpaceLeft()) {
            if (_storeOpen) {
                closeStoreAndDeleteFiles();
            }
            retire();
        }
        return false;
    }
    // no folder serves the domain: (a), the whole domain with what it kept; the controller retires when no Space is left
    qCInfo(lcFpDomain) << "Finishing the removal of" << stored << "that a quit interrupted: removing domain" << _domainId;
    for (const auto &spaceId : std::as_const(stored)) {
        _spacesToRemove.insert(spaceId);
    }
    removeDomainForSpaces([] { });
    return true;
}

void DomainController::setLocalCheckLimit(int entries)
{
    _localCheckLimit = std::max(entries, 0);
}

void DomainController::setLocalCheckHook(LocalCheckHook hook)
{
    localCheckHook() = std::move(hook);
}

void DomainController::setLocalCheckDoneHook(LocalCheckDoneHook hook)
{
    localCheckDoneHook() = std::move(hook);
}

void DomainController::setDatalessFlag(quint32 flag)
{
    datalessFlag() = flag ? flag : defaultDatalessFlag;
}

bool DomainController::isCheckingLocalContent() const
{
    return std::any_of(_drains.cbegin(), _drains.cend(), [](const Drain &drain) { return drain.checking; });
}

QSet<QString> DomainController::spacesBeingRemoved() const
{
    const QStringList ids =
        ConfigFile::makeQSettings().value(QStringLiteral("FileProvider/%1/removingSpaces").arg(_accountUuid.toString(QUuid::WithoutBraces))).toStringList();
    return QSet<QString>(ids.cbegin(), ids.cend());
}

void DomainController::markBeingRemoved(const QString &spaceId, bool removing)
{
    auto marked = spacesBeingRemoved();
    if (marked.contains(spaceId) == removing) {
        return;
    }
    if (removing) {
        marked.insert(spaceId);
    } else {
        marked.remove(spaceId);
    }
    auto settings = ConfigFile::makeQSettings();
    const QString key = QStringLiteral("FileProvider/%1/removingSpaces").arg(_accountUuid.toString(QUuid::WithoutBraces));
    if (marked.isEmpty()) {
        settings.remove(key);
    } else {
        QStringList ids(marked.cbegin(), marked.cend());
        ids.sort();
        settings.setValue(key, ids);
    }
}

void DomainController::resumeRemovals()
{
    if (_shutDown || !_storeOpen) {
        return;
    }
    for (const auto &spaceId : spacesBeingRemoved()) {
        if (!_store.space(spaceId)) {
            // its rows went, the mark stayed (a quit between the two)
            markBeingRemoved(spaceId, false);
            continue;
        }
        if (_attached.contains(spaceId) || _drains.contains(spaceId) || _spacesToRemove.contains(spaceId)) {
            continue;
        }
        qCInfo(lcFpDomain) << "Space" << spaceId << "was being removed when the app quit: removing it again";
        QPointer<DomainController> guard(this);
        removeSpace(spaceId, {});
        if (!guard) {
            return;
        }
    }
}

std::chrono::milliseconds DomainController::startRetryInterval() const
{
    return _startRetryTimer->intervalAsDuration();
}

void DomainController::setStartRetryInterval(std::chrono::milliseconds interval)
{
    _startRetryTimer->setInterval(std::max(interval, std::chrono::milliseconds(1)));
}

bool DomainController::isUserDisabled() const
{
    return _userDisabled;
}

// Attaching

void DomainController::attachSpace(const VfsSetupParams &params, AttachCompletion completion)
{
    if (_shutDown) {
        completion(tr("The File Provider domain is shut down"), {});
        return;
    }
    if (params.spaceId.isEmpty()) {
        completion(tr("The folder has no Space"), {});
        return;
    }
    // attached again before its removal is done: it stays. A domain removal in flight goes on for the others; whatever it
    // ends with, this Space's rows stay (a retried removal never takes it), and the attach, queued behind the removal, sets
    // it up in the domain that is there then
    if (_spacesToRemove.remove(params.spaceId)) {
        qCInfo(lcFpDomain) << "Space" << params.spaceId << "attached again before the domain removal for it was done: it stays";
    }
    // its removal is over: it stays
    markBeingRemoved(params.spaceId, false);
    if (_drains.contains(params.spaceId)) {
        // its service carries on, for the folder now
        qCInfo(lcFpDomain) << "Space" << params.spaceId << "attached again while it drained";
        endDrain(params.spaceId, /*keepService=*/true)();
    }
    _queue.append({params.spaceId, params.baseUrl(), params.folderDisplayName, std::move(completion)});
    processQueue();
}

void DomainController::processQueue()
{
    if (_processing) {
        // the loop below picks it up
        return;
    }
    _processing = true;
    while (!_busy && !_shutDown && !_queue.isEmpty()) {
        _busy = true;
        _current = _queue.takeFirst();
        runCurrent();
    }
    _processing = false;
}

void DomainController::runCurrent()
{
    if (!_domainReady) {
        setupDomain();
        return;
    }
    attachCurrent();
}

void DomainController::finishCurrent(const QString &error, const QString &filesystemRoot)
{
    if (!_current) {
        return;
    }
    PendingAttach attach = std::move(*_current);
    _current.reset();
    _busy = false;
    if (!error.isEmpty()) {
        qCWarning(lcFpDomain) << "Attaching Space" << attach.spaceId << "failed:" << error;
    } else {
        qCInfo(lcFpDomain) << "Attached Space" << attach.spaceId << "at" << filesystemRoot;
    }
    if (attach.completion) {
        attach.completion(error, error.isEmpty() ? filesystemRoot : QString());
    }
    processQueue();
    checkPendingRemoval();
}

void DomainController::failAll(const QString &error)
{
    qCWarning(lcFpDomain) << "Domain" << _domainId << ":" << error;
    QList<PendingAttach> failed;
    if (_current) {
        failed.append(std::move(*_current));
        _current.reset();
    }
    failed.append(std::move(_queue));
    _queue.clear();
    _busy = false;
    QPointer<DomainController> guard(this);
    for (const auto &attach : std::as_const(failed)) {
        if (attach.completion) {
            attach.completion(error, {});
        }
    }
    if (!guard) {
        return;
    }
    const bool stranded = std::any_of(_attached.cbegin(), _attached.cend(), [](const AttachedSpace &space) { return !space.draining; });
    // removals a quit interrupted run once the domain is set up: also when no folder could attach now
    const auto beingRemoved = spacesBeingRemoved();
    const bool removalsWait =
        _storeOpen && std::any_of(beingRemoved.cbegin(), beingRemoved.cend(), [this](const QString &spaceId) { return _store.space(spaceId).has_value(); });
    if (!_domainReady && !_shutDown && (stranded || removalsWait)) {
        // set up again for the Spaces that stayed (a Space was removed with the domain), and that failed: they have no domain
        setupFailedForAttached(error);
    }
    processQueue();
    checkPendingRemoval();
}

void DomainController::setupFailedForAttached(const QString &error)
{
    _setupRetryPending = true;
    qCWarning(lcFpDomain) << "Domain" << _domainId << "could not be set up again for its Spaces:" << error << "- trying again in"
                          << _startRetryTimer->interval() << "ms";
    const QStringList spaceIds = _attached.keys();
    QPointer<DomainController> guard(this);
    for (const auto &spaceId : spaceIds) {
        if (!guard) {
            return;
        }
        if (_attached.contains(spaceId) && !_attached.value(spaceId).draining) {
            reportSpaceState(spaceId, Vfs::BackendState::Error, error);
        }
    }
    if (guard) {
        _startRetryTimer->start();
    }
}

void DomainController::setupDomain()
{
    if (!_account) {
        failAll(tr("The account is gone"));
        return;
    }
    if (!ensureHost()) {
        failAll(tr("File Provider backend not available in this build"));
        return;
    }
    if (const QString error = openStore(); !error.isEmpty()) {
        failAll(error);
        return;
    }

    _displayName = domainDisplayName(_account);
    QPointer<DomainController> guard(this);
    _host->addDomain(_displayName, [this, guard](const QString &error) {
        if (!guard || _shutDown) {
            return;
        }
        if (!error.isEmpty()) {
            failAll(tr("Could not add the File Provider domain: %1").arg(error));
            return;
        }
        _host->domainRootPath([this, guard](const QString &pathError, const QString &path) {
            if (!guard || _shutDown) {
                return;
            }
            if (!pathError.isEmpty() || path.isEmpty()) {
                failAll(tr("Could not find the directory of the File Provider domain: %1").arg(pathError));
                return;
            }
            _domainRoot = path.endsWith(QLatin1Char('/')) ? path : path + QLatin1Char('/');
            // before any Space attaches, so that each knows; a switched-off domain is set up all the same
            queryUserEnabled([this, guard] {
                if (!guard || _shutDown) {
                    return;
                }
                finishDomainSetup();
            });
        });
    });
}

void DomainController::finishDomainSetup()
{
    _domainReady = true;
    _domainRemoved = false;
    qCInfo(lcFpDomain) << "Domain" << _domainId << _displayName << "at" << _domainRoot;
    // signed out before the domain was set up: it stays disconnected, for that reason now
    const bool signedOut = anySpaceSignedOut();
    if (!signedOut) {
        // the last quit disconnected it temporarily; harmless when it isn't
        _host->reconnectDomain();
    }
    _host->connectBackend(this);
    if (signedOut) {
        disconnectForSignOut();
    }
    QPointer<DomainController> guard(this);
    if (std::exchange(_setupRetryPending, false)) {
        // the Spaces that stayed have the domain again, whichever setup it was
        const QStringList spaceIds = _attached.keys();
        for (const auto &spaceId : spaceIds) {
            if (guard && _attached.contains(spaceId) && !_attached.value(spaceId).draining) {
                reportSpaceState(spaceId, Vfs::BackendState::Idle, {});
            }
        }
        if (!guard) {
            return;
        }
    }
    // removals a quit interrupted, once the attach in flight is done
    QMetaObject::invokeMethod(this, &DomainController::resumeRemovals, Qt::QueuedConnection);
    if (!_current) {
        // set up again after a Space was removed (onDomainRemoved())
        _busy = false;
        processQueue();
        checkPendingRemoval();
        return;
    }
    if (_current->cancelled) {
        finishCurrent(tr("The Space %1 was detached").arg(_current->spaceId), {});
        return;
    }
    attachCurrent();
}

bool DomainController::ensureHost()
{
    if (_host) {
        return true;
    }
    const auto &factory = hostFactory();
    _host = factory ? factory(_domainId, this) : defaultHost(_domainId, this);
    if (!_host) {
        return false;
    }
    connect(_host, &FileProviderHost::backendConnected, this, &DomainController::onBackendConnected);
    connect(_host, &FileProviderHost::backendDisconnected, this, &DomainController::onBackendDisconnected);
    connect(_host, &FileProviderHost::domainUserEnabledChanged, this, &DomainController::setUserEnabled);
    return true;
}

QString DomainController::openStore()
{
    if (_storeOpen) {
        return {};
    }
    const QString dir = accountDataDir(_accountUuid);
    if (!QDir().mkpath(dir)) {
        return tr("Could not create the directory %1").arg(dir);
    }
    // an error leaves the file alone: it may hold the only record of the domain's items
    const auto opened = _store.open(dir + QStringLiteral("items.db"));
    if (!opened) {
        return tr("Could not open the File Provider item store: %1").arg(opened.error());
    }
    _storeOpen = true;
    _freshStorePendingSignal = _store.isFresh();
    if (_store.isFresh()) {
        qCInfo(lcFpDomain) << "New item store for domain" << _domainId << "- the Spaces are recorded again as they attach";
    }
    return {};
}

bool DomainController::hasStoredRoot(const QString &spaceId)
{
    const auto space = _store.space(spaceId);
    return space && !space->rootItemId.isEmpty() && _store.item(space->rootItemId);
}

QString DomainController::uniqueFolderName(const QString &displayName, const QString &spaceId)
{
    QString base = displayName;
    base.replace(QLatin1Char('/'), QLatin1Char('-'));
    base.replace(QLatin1Char(':'), QLatin1Char('-'));
    base = base.trimmed();
    if (base.isEmpty()) {
        base = QStringLiteral("Space");
    }

    QSet<QString> taken;
    const auto rows = _store.spaces();
    for (const auto &row : rows) {
        if (row.spaceId != spaceId) {
            // Finder's default volume format ignores case and normalisation
            taken.insert(ConflictPolicy::clashKey(row.folderName));
        }
    }
    QString candidate = base;
    for (int n = 2; taken.contains(ConflictPolicy::clashKey(candidate)); ++n) {
        candidate = QStringLiteral("%1 (%2)").arg(base).arg(n);
    }
    return candidate;
}

SpaceRow DomainController::spaceRowFor(const PendingAttach &attach)
{
    SpaceRow row;
    if (const auto existing = _store.space(attach.spaceId)) {
        row = *existing;
    }
    row.spaceId = attach.spaceId;
    row.davUrl = attach.davUrl;
    // chosen once: the display name may change between launches, the Finder path must not
    if (row.folderName.isEmpty()) {
        row.folderName = uniqueFolderName(attach.folderDisplayName, attach.spaceId);
    }
    return row;
}

QString DomainController::filesystemRootFor(const QString &folderName) const
{
    return _domainRoot + folderName + QLatin1Char('/');
}

void DomainController::attachCurrent()
{
    const QString spaceId = _current->spaceId;

    // Vfs::start() may run again before a previous start finished
    const auto attached = _attached.constFind(spaceId);
    if (attached != _attached.cend()) {
        finishCurrent({}, filesystemRootFor(attached->folderName));
        return;
    }

    const SpaceRow row = spaceRowFor(*_current);
    if (!_store.upsertSpace(row)) {
        finishCurrent(tr("Could not record the Space %1").arg(spaceId), {});
        return;
    }

    const auto &factory = spaceServiceFactory();
    SpaceService *service = factory ? factory(_account.data(), row, &_store, _host, this) : new SpaceBackend(_account.data(), row, &_store, _host, this);
    if (!service) {
        finishCurrent(tr("Could not create the backend of Space %1").arg(spaceId), {});
        return;
    }
    connect(service, &SpaceService::stateChanged, this,
        [this, spaceId](Vfs::BackendState state, const QString &message) { reportSpaceState(spaceId, state, message); });
    const auto hostState = _hostStates.constFind(spaceId);
    if (hostState != _hostStates.cend()) {
        service->setHostState(*hostState);
    }
    _attached.insert(spaceId, {service, row.folderName});
    if (_userDisabled) {
        reportUserDisabled(spaceId);
    }
    // a Space attached again after the last signed-out one was detached: its state, if not Online, was pushed before
    endSignOutIfOver();

    // in the background: the attach needs no network
    QPointer<DomainController> guard(this);
    startSpace(spaceId);
    if (!guard) {
        return;
    }
    finishCurrent({}, filesystemRootFor(row.folderName));
}

void DomainController::startSpace(const QString &spaceId)
{
    const auto attached = _attached.find(spaceId);
    if (_shutDown || attached == _attached.end() || attached->started || attached->starting) {
        return;
    }
    if (_hostStates.value(spaceId, Vfs::HostState::Online) != Vfs::HostState::Online) {
        // it would only fail: setHostState() starts it when the host is back
        return;
    }
    attached->starting = true;

    SpaceService *service = attached->service;
    const qint64 seqBefore = _store.currentSeq();
    const bool rootStoredBefore = hasStoredRoot(spaceId);
    QPointer<DomainController> guard(this);
    QPointer<SpaceService> serviceGuard(service);
    qCInfo(lcFpDomain) << "Starting Space" << spaceId;
    service->start([this, guard, serviceGuard, spaceId, seqBefore, rootStoredBefore](const Error &error, const Item &) {
        if (!guard) {
            return;
        }
        // a new root row is a new entry of the root listing, whether or not the start succeeded
        bool signalled = false;
        if (!_shutDown && _storeOpen && !rootStoredBefore && hasStoredRoot(spaceId)) {
            _host->signalEnumerator(workingSetId());
            signalled = true;
        }
        auto attached = _attached.find(spaceId);
        if (_shutDown || attached == _attached.end() || !serviceGuard || attached->service != serviceGuard) {
            // detached meanwhile (its stop() answers the start)
            return;
        }
        attached->starting = false;

        if (error && _hostStates.value(spaceId, Vfs::HostState::Online) != Vfs::HostState::Online) {
            // ended by the host state leaving Online (the service ends what is in flight then): no failure of the Space,
            // the folder knows its own state; setHostState() starts it again once Online
            qCInfo(lcFpDomain) << "Starting Space" << spaceId << "ended by its host state:" << error.message;
            return;
        }
        if (error && attached->draining) {
            // what waits for it can't be handed over
            finishDrain(spaceId, _drains.value(spaceId).serial, error.message.isEmpty() ? tr("The Space could not start") : error.message);
            return;
        }
        if (error) {
            attached->startFailed = true;
            const bool offline = error.code == ErrorCode::ServerUnreachable || error.code == ErrorCode::NotAuthenticated;
            const QString message = error.message.isEmpty() ? tr("Could not start the Space %1").arg(spaceId) : error.message;
            qCWarning(lcFpDomain) << "Starting Space" << spaceId << "failed:" << message << "- trying again later";
            if (!_startRetryTimer->isActive()) {
                _startRetryTimer->start();
            }
            reportSpaceState(spaceId, offline ? Vfs::BackendState::Offline : Vfs::BackendState::Error, message);
            return;
        }

        attached->started = true;
        const bool recovered = std::exchange(attached->startFailed, false);
        qCInfo(lcFpDomain) << "Started Space" << spaceId;
        // the Space's rows changed, or the store is new and the system's anchors are foreign
        if (!signalled && (_store.currentSeq() != seqBefore || _freshStorePendingSignal)) {
            _host->signalEnumerator(workingSetId());
        }
        _freshStorePendingSignal = false;
        serviceGuard->requestScan();
        if (guard && recovered) {
            reportSpaceState(spaceId, Vfs::BackendState::Idle, {});
        }
    });
}

void DomainController::retryStarts()
{
    if (_setupRetryPending && !_domainReady && !_busy && !_current && _queue.isEmpty() && !_shutDown) {
        // the Spaces that stayed still have no domain
        qCInfo(lcFpDomain) << "Setting domain" << _domainId << "up again";
        _busy = true;
        setupDomain();
        return;
    }
    if (!_spacesToRemove.isEmpty() && !_removingDomain) {
        // a removal that failed
        removeDomainForSpaces([] { });
    }
    QStringList failed;
    for (auto it = _attached.cbegin(); it != _attached.cend(); ++it) {
        if (it->startFailed && !it->starting) {
            failed.append(it.key());
        }
    }
    QPointer<DomainController> guard(this);
    for (const auto &spaceId : std::as_const(failed)) {
        if (!guard) {
            return;
        }
        startSpace(spaceId);
    }
}

void DomainController::detachSpace(const QString &spaceId)
{
    if (_drains.contains(spaceId)) {
        // removed: it drains, nobody stops that but its end
        return;
    }
    dropSpace(spaceId);
    // the detached Space may have been the last signed-out one (none left: nothing to serve, the next push decides)
    if (!_attached.isEmpty()) {
        endSignOutIfOver();
    }
}

void DomainController::dropSpace(const QString &spaceId)
{
    QList<PendingAttach> dropped;
    for (auto it = _queue.begin(); it != _queue.end();) {
        if (it->spaceId == spaceId) {
            dropped.append(std::move(*it));
            it = _queue.erase(it);
        } else {
            ++it;
        }
    }
    _hostStates.remove(spaceId);
    _spaceStates.remove(spaceId);

    const auto attached = _attached.find(spaceId);
    if (attached != _attached.end()) {
        SpaceService *service = attached->service;
        _attached.erase(attached);
        service->disconnect(this);
        service->stop();
        // later: this may run inside one of its signals
        service->deleteLater();
        qCInfo(lcFpDomain) << "Detached Space" << spaceId;
    }

    if (_current && _current->spaceId == spaceId) {
        // waiting for the domain setup: fails when that is done
        _current->cancelled = true;
    }

    for (const auto &attach : std::as_const(dropped)) {
        if (attach.completion) {
            attach.completion(tr("The Space %1 was detached").arg(spaceId), {});
        }
    }
}

void DomainController::removeSpace(const QString &spaceId, std::function<void()> completion)
{
    const auto done = [completion] {
        if (completion) {
            completion();
        }
    };

    if (_drains.contains(spaceId)) {
        // being removed already
        done();
        return;
    }
    // not detachSpace(): this may remove the domain (Vfs::stop() detached the Space before)
    dropSpace(spaceId);
    if (_shutDown) {
        done();
        return;
    }
    if (!_storeOpen && QFileInfo::exists(accountDataDir(_accountUuid) + QStringLiteral("items.db"))) {
        // its row may be left from an earlier launch
        if (const QString error = openStore(); !error.isEmpty()) {
            qCWarning(lcFpDomain) << "Could not remove Space" << spaceId << ":" << error;
        }
    }
    if (_storeOpen && _store.space(spaceId)) {
        // its items are in the domain: never announced deleted while the system may hold a change below them it hasn't handed
        // over. Until that is done, also across a quit
        markBeingRemoved(spaceId, true);
        if (!_removingDomain && othersStay(spaceId)) {
            drainSpace(spaceId, done);
            return;
        }
        // every Space goes: with the domain, whose removal keeps unsynced changes (and covers the drains in flight)
        qCInfo(lcFpDomain) << "Removing Space" << spaceId << "with the domain, unsynced changes are preserved";
        _spacesToRemove.insert(spaceId);
        removeDomainForSpaces(done);
        return;
    }
    removeDomainIfUnused(spaceId, done);
}

bool DomainController::othersStay(const QString &spaceId)
{
    for (auto it = _attached.cbegin(); it != _attached.cend(); ++it) {
        if (it.key() != spaceId && !it->draining) {
            return true;
        }
    }
    if ((_current && _current->spaceId != spaceId) || std::any_of(_queue.cbegin(), _queue.cend(), [&](const PendingAttach &attach) {
            return attach.spaceId != spaceId;
        })) {
        return true;
    }
    const auto rows = _store.spaces();
    const auto beingRemoved = spacesBeingRemoved();
    return std::any_of(rows.cbegin(), rows.cend(), [&](const SpaceRow &row) {
        return row.spaceId != spaceId && !_drains.contains(row.spaceId) && !_spacesToRemove.contains(row.spaceId) && !beingRemoved.contains(row.spaceId);
    });
}

void DomainController::drainSpace(const QString &spaceId, std::function<void()> done)
{
    const SpaceRow row = *_store.space(spaceId);
    if (row.rootItemId.isEmpty() || !_store.item(row.rootItemId)) {
        // never started: nothing of it is in the domain
        qCInfo(lcFpDomain) << "Removed Space" << spaceId << "(nothing of it was in the domain)";
        if (!_store.removeSpace(spaceId)) {
            qCWarning(lcFpDomain) << "Could not remove Space" << spaceId << "from the item store";
        } else {
            markBeingRemoved(spaceId, false);
        }
        done();
        return;
    }
    if (!_domainReady || !ensureHost() || !isServerReachable()) {
        // no barrier to be had (the domain isn't set up here, or the server can't take what waits): with the domain
        qCInfo(lcFpDomain) << "Removing Space" << spaceId << "with the domain: it can't drain now";
        _spacesToRemove.insert(spaceId);
        removeDomainForSpaces(std::move(done));
        return;
    }
    // what only this computer has (the backend never saw it) the barrier doesn't wait for: only the domain's removal keeps it
    if (_keptLocal.contains(spaceId)) {
        qCInfo(lcFpDomain) << "Removing Space" << spaceId << "with the domain: it kept items local (ExcludedFromSync)";
        _spacesToRemove.insert(spaceId);
        removeDomainForSpaces(std::move(done));
        return;
    }

    // it counts as draining from here: the timeout covers the local check too
    const quint64 serial = ++_nextDrainSerial;
    _drains.insert(spaceId, {serial, std::move(done), /*checking=*/true});
    qCInfo(lcFpDomain) << "Space" << spaceId << "is being removed: checking its local folder first";
    QTimer::singleShot(_drainTimeout, this, [this, spaceId, serial] {
        const auto drain = _drains.constFind(spaceId);
        const bool checking = drain != _drains.cend() && drain->serial == serial && drain->checking;
        finishDrain(spaceId, serial, checking ? tr("Timed out checking the local folder") : tr("Timed out waiting for the local changes"));
    });
    checkLocalContent(spaceId, serial, filesystemRootFor(row.folderName));
}

void DomainController::checkLocalContent(const QString &spaceId, quint64 serial, const QString &root)
{
    // everything the worker needs is its own: it may outlive this controller
    std::shared_ptr<const ExcludedFiles> excludes = ConflictPolicy::createDefaultExcludes();
    const int limit = _localCheckLimit;
    const quint32 dataless = datalessFlag();
    const LocalCheckHook hook = localCheckHook();
    const LocalCheckDoneHook doneHook = localCheckDoneHook();
    auto localOnly = std::make_shared<QString>();
    QThread *worker = QThread::create([root, excludes, limit, dataless, hook, doneHook, localOnly] {
        const int rootErrno = hook ? hook(root) : 0;
        *localOnly = localOnlyContentAt(root, *excludes, limit, dataless, rootErrno);
        if (doneHook) {
            doneHook(root, *localOnly);
        }
    });
    worker->setObjectName(QStringLiteral("FileProvider local check"));
    // the thread object lives on this thread: both run here once the worker is done; the second not when this controller is gone
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    connect(worker, &QThread::finished, this, [this, spaceId, serial, localOnly] { onLocalContentChecked(spaceId, serial, *localOnly); });
    worker->start();
}

void DomainController::onLocalContentChecked(const QString &spaceId, quint64 serial, const QString &localOnly)
{
    const auto drain = _drains.find(spaceId);
    if (_shutDown || drain == _drains.end() || drain->serial != serial || !drain->checking) {
        // ended meanwhile: timed out, attached again, gone with the domain
        qCInfo(lcFpDomain) << "The local check of Space" << spaceId << "ended after its removal went on without it";
        return;
    }
    drain->checking = false;
    if (!localOnly.isEmpty()) {
        finishDrain(spaceId, serial, tr("Its local folder holds %1").arg(localOnly));
        return;
    }
    // what may have changed while the folder was checked
    if (!_domainReady || !ensureHost() || !isServerReachable()) {
        finishDrain(spaceId, serial, tr("It can't drain now"));
        return;
    }
    if (!othersStay(spaceId)) {
        finishDrain(spaceId, serial, tr("No other Space stays"));
        return;
    }
    startDrainService(spaceId, serial);
}

void DomainController::startDrainService(const QString &spaceId, quint64 serial)
{
    const auto row = _storeOpen ? _store.space(spaceId) : std::nullopt;
    if (!row) {
        finishDrain(spaceId, serial, tr("The Space is not stored any more"));
        return;
    }
    // what waits for it is uploaded by its own service, as before the folder went
    const auto &factory = spaceServiceFactory();
    SpaceService *service = factory ? factory(_account.data(), *row, &_store, _host, this) : new SpaceBackend(_account.data(), *row, &_store, _host, this);
    if (!service) {
        finishDrain(spaceId, serial, tr("The Space could not start"));
        return;
    }
    AttachedSpace drainingSpace;
    drainingSpace.service = service;
    drainingSpace.folderName = row->folderName;
    drainingSpace.draining = true;
    _attached.insert(spaceId, drainingSpace);
    qCInfo(lcFpDomain) << "Space" << spaceId << "drains: removed once every local change below" << row->rootItemId << "is handed over";

    QPointer<DomainController> guard(this);
    startSpace(spaceId);
    if (!guard || !_drains.contains(spaceId) || _drains.value(spaceId).serial != serial) {
        return;
    }
    _host->waitForChangesBelow(row->rootItemId, [this, guard, spaceId, serial](const QString &error) {
        if (guard) {
            finishDrain(spaceId, serial, error);
        }
    });
}

std::function<void()> DomainController::endDrain(const QString &spaceId, bool keepService)
{
    const auto drain = _drains.take(spaceId);
    const auto attached = _attached.find(spaceId);
    if (attached != _attached.end()) {
        if (keepService) {
            attached->draining = false;
            connect(attached->service, &SpaceService::stateChanged, this,
                [this, spaceId](Vfs::BackendState state, const QString &message) { reportSpaceState(spaceId, state, message); });
        } else {
            SpaceService *service = attached->service;
            _attached.erase(attached);
            service->disconnect(this);
            service->stop();
            service->deleteLater();
        }
    }
    return drain.done ? drain.done : std::function<void()>([] { });
}

void DomainController::finishDrain(const QString &spaceId, quint64 serial, const QString &error)
{
    const auto drain = _drains.constFind(spaceId);
    if (_shutDown || drain == _drains.cend() || drain->serial != serial) {
        // ended otherwise meanwhile
        return;
    }
    const auto done = endDrain(spaceId, /*keepService=*/false);
    if (!error.isEmpty()) {
        qCWarning(lcFpDomain) << "Space" << spaceId << "could not drain:" << error << "- removing it with the domain";
        _spacesToRemove.insert(spaceId);
        removeDomainForSpaces(done);
        return;
    }
    if (!othersStay(spaceId)) {
        // the Spaces that stayed went meanwhile: (a), the domain goes
        qCInfo(lcFpDomain) << "Space" << spaceId << "drained, and no other Space stays: removing the domain";
        _spacesToRemove.insert(spaceId);
        removeDomainForSpaces(done);
        return;
    }
    // nothing below it waits to be handed over: its items can go as deletions
    qCInfo(lcFpDomain) << "Space" << spaceId << "drained: removing its items";
    if (!_store.removeSpace(spaceId)) {
        qCWarning(lcFpDomain) << "Could not remove Space" << spaceId << "from the item store";
    } else {
        markBeingRemoved(spaceId, false);
    }
    if (_host) {
        _host->signalEnumerator(workingSetId());
    }
    qCInfo(lcFpDomain) << "Removed Space" << spaceId;
    done();
}

void DomainController::removeDomainForSpaces(std::function<void()> done)
{
    if (_shutDown || _removingDomain) {
        // the removal in flight covers them: their rows go when it is done
        done();
        return;
    }
    if (_busy || _current || !_queue.isEmpty()) {
        // not while the domain is set up
        _removalPending = true;
        done();
        return;
    }
    _removalPending = false;
    if (_domainRemoved) {
        // the system has nothing of the domain: only the rows
        onDomainRemoved({});
        done();
        return;
    }
    removeDomain(std::move(done));
}

bool DomainController::noSpaceLeft()
{
    return _attached.isEmpty() && !_current && _queue.isEmpty() && (!_storeOpen || _store.spaces().isEmpty());
}

void DomainController::removeDomainIfUnused(const QString &removedSpaceId, std::function<void()> done)
{
    if (_shutDown || _removingDomain) {
        // the removal in flight covers it
        done();
        return;
    }
    if (_busy || _current || !_queue.isEmpty()) {
        _removalPending = true;
        done();
        return;
    }
    _removalPending = false;
    if (!_attached.isEmpty()) {
        done();
        return;
    }
    if (!_storeOpen) {
        // no store: the domain was never set up here (no file), or its rows can't be read (kept, with the domain)
        retire();
        done();
        return;
    }
    const auto rows = _store.spaces();
    for (const auto &row : rows) {
        if (row.spaceId != removedSpaceId) {
            done();
            return;
        }
    }
    removeDomain(std::move(done));
}

void DomainController::checkPendingRemoval()
{
    if (!_removalPending || _busy || _current || !_queue.isEmpty()) {
        return;
    }
    if (!_spacesToRemove.isEmpty()) {
        removeDomainForSpaces([] { });
    } else {
        removeDomainIfUnused({}, [] { });
    }
}

void DomainController::removeDomain(std::function<void()> done)
{
    // removals a quit interrupted go with it too
    if (_storeOpen) {
        for (const auto &spaceId : spacesBeingRemoved()) {
            if (_store.space(spaceId) && !_attached.contains(spaceId)) {
                _spacesToRemove.insert(spaceId);
            }
        }
    }
    // the drains in flight go with the domain: no barrier, no second removal for them
    QList<std::function<void()>> covered;
    for (const auto &drained : _drains.keys()) {
        qCInfo(lcFpDomain) << "The draining Space" << drained << "goes with the domain";
        _spacesToRemove.insert(drained);
        covered.append(endDrain(drained, /*keepService=*/false));
    }
    const auto drainsDone = [covered] {
        for (const auto &drainDone : covered) {
            drainDone();
        }
    };
    done = [done = std::move(done), drainsDone] {
        drainsDone();
        done();
    };
    // the last Space: the domain goes, and what the system knew of it (an added domain is asked again)
    _removingDomain = true;
    _busy = true;
    _domainReady = false;
    _userDisabled = false;
    _signedOutDisconnected = false;
    _authResolvePending = false;
    _unreachableResolvePending = false;
    _reconnectedWhileUnreachable = false;
    _scanWhenReachable = false;
    _serverUnreachable = false;
    // the system's replica goes with the domain
    forgetDelivered();
    if (!ensureHost()) {
        // no host, no domain: only the rows
        onDomainRemoved({});
        done();
        return;
    }
    QPointer<DomainController> guard(this);
    _host->removeDomain(FileProviderHost::RemovalMode::PreserveDirtyUserData, [this, guard, done](const QString &error, const QString &preservedPath) {
        if (!guard) {
            done();
            return;
        }
        if (!error.isEmpty()) {
            qCWarning(lcFpDomain) << "Removing domain" << _domainId << "failed:" << error;
        } else {
            qCInfo(lcFpDomain) << "Removed domain" << _domainId;
        }
        if (!preservedPath.isEmpty()) {
            qCWarning(lcFpDomain) << "Unsynced changes of domain" << _domainId << "were kept at" << preservedPath;
            // for whoever shows it, after the folders and this controller are gone
            auto settings = ConfigFile::makeQSettings();
            FileProviderPreservedData::add(settings, _accountUuid, preservedPath);
            Q_EMIT userDataPreserved(preservedPath);
            if (!guard) {
                done();
                return;
            }
        }
        _host->connectBackend(nullptr);
        onDomainRemoved(error);
        done();
    });
}

void DomainController::onDomainRemoved(const QString &error)
{
    _removingDomain = false;
    _busy = false;
    if (_shutDown) {
        return;
    }
    if (!error.isEmpty()) {
        if (!_spacesToRemove.isEmpty()) {
            // the system still has their items: they stay, and so do their rows, until a removal succeeds
            qCWarning(lcFpDomain) << "The Spaces" << _spacesToRemove.values() << "stay in domain" << _domainId << "until it can be removed; trying again in"
                                  << _startRetryTimer->interval() << "ms";
            _startRetryTimer->start();
        } else {
            // the Spaces it was for were attached again meanwhile: nothing waits for it, the domain is set up as it is
            qCInfo(lcFpDomain) << "The removal of domain" << _domainId << "failed; no Space waits for it any more";
        }
    } else {
        _domainRemoved = true;
        // what only this computer had was preserved with the domain: a later removal of any Space may drain
        _keptLocal.clear();
        // the system has nothing of the domain now: the rows can go without a word to it
        for (const auto &spaceId : std::as_const(_spacesToRemove)) {
            if (_storeOpen && !_store.removeSpace(spaceId)) {
                qCWarning(lcFpDomain) << "Could not remove Space" << spaceId << "from the item store";
                continue;
            }
            markBeingRemoved(spaceId, false);
            qCInfo(lcFpDomain) << "Removed Space" << spaceId;
        }
        _spacesToRemove.clear();
        if (_storeOpen && !_store.setMaterialized({})) {
            qCWarning(lcFpDomain) << "Could not forget the materialised items of domain" << _domainId;
        }
    }
    if (noSpaceLeft()) {
        closeStoreAndDeleteFiles();
        retire();
        return;
    }
    if (!_queue.isEmpty()) {
        // attached again while the domain went: set it up anew
        processQueue();
    } else if (!_attached.isEmpty()) {
        // the Spaces that stay get the domain back; their items are enumerated afresh
        qCInfo(lcFpDomain) << "Setting domain" << _domainId << "up again for" << _attached.keys();
        _busy = true;
        setupDomain();
    }
    // else only stored Spaces: the next attach sets the domain up
}

void DomainController::closeStoreAndDeleteFiles()
{
    const QString path = accountDataDir(_accountUuid) + QStringLiteral("items.db");
    _store.close();
    _storeOpen = false;
    _freshStorePendingSignal = false;
    _materialized.clear();
    forgetDelivered();
    // no rows, nothing being removed
    ConfigFile::makeQSettings().remove(QStringLiteral("FileProvider/%1/removingSpaces").arg(_accountUuid.toString(QUuid::WithoutBraces)));
    for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
        QFile file(path + suffix);
        if (file.exists() && !file.remove()) {
            qCWarning(lcFpDomain) << "Could not delete" << file.fileName() << ":" << file.errorString();
        }
    }
}

void DomainController::retire()
{
    _shutDown = true;
    auto &controllers = registry();
    const auto it = controllers.constFind(_accountUuid);
    if (it != controllers.cend() && it.value() == this) {
        controllers.erase(it);
    }
    // never deleted right away: we may be inside a host signal or completion
    deleteLater();
}

void DomainController::shutdown(bool disconnectDomain)
{
    if (_shutDown) {
        return;
    }
    _shutDown = true;
    qCInfo(lcFpDomain) << "Shutting down domain" << _domainId;

    _startRetryTimer->stop();
    failAll(tr("The File Provider domain is shut down"));
    const auto attached = std::exchange(_attached, {});
    for (const auto &space : attached) {
        space.service->disconnect(this);
        space.service->stop();
        space.service->deleteLater();
    }

    if (_host) {
        if (disconnectDomain && _domainReady) {
            _host->disconnectDomain(tr("%1 is not running").arg(Theme::instance()->appNameGUI()), true);
        }
        _host->connectBackend(nullptr);
    }
    _domainReady = false;
    if (_storeOpen) {
        _store.close();
        _storeOpen = false;
    }
    // the drains end unfinished: their Spaces stay stored (the next launch has their rows, without a folder)
    const auto drains = std::exchange(_drains, {});
    retire();
    for (const auto &drain : drains) {
        if (drain.done) {
            drain.done();
        }
    }
}

void DomainController::setHostState(const QString &spaceId, Vfs::HostState state)
{
    const auto previous = _hostStates.value(spaceId, Vfs::HostState::Online);
    _hostStates.insert(spaceId, state);
    if (state == Vfs::HostState::Offline || state == Vfs::HostState::SignedOut) {
        _serverUnreachable = true;
    }

    // the Space first: its requests reply NotAuthenticated before the domain goes
    const auto attached = _attached.constFind(spaceId);
    if (attached != _attached.cend()) {
        attached->service->setHostState(state);
    }

    const bool changed = state != previous;
    if (state == Vfs::HostState::SignedOut) {
        if (changed) {
            disconnectForSignOut();
        }
        return;
    }

    // each once per change of the domain's condition, not once per Space; checked on every push, also of an unchanged state
    // (a Space attached again pushes the state it had before)
    const bool reconnected = endSignOutIfOver();
    bool scan = false;
    if (state == Vfs::HostState::Online && _serverUnreachable && isServerReachable()) {
        // the account is back online: only a Space being Online says so (a paused one knows nothing of the server)
        _serverUnreachable = false;
        const bool reconnect = !std::exchange(_reconnectedWhileUnreachable, false) && !reconnected;
        resolveError(ErrorCode::ServerUnreachable, reconnect);
        // after a sign-in: what changed meanwhile
        scan = std::exchange(_scanWhenReachable, false);
    } else if (previous == Vfs::HostState::Paused && state == Vfs::HostState::Online) {
        // this Space's requests were refused while it was paused; the domain stayed connected
        resolveError(ErrorCode::ServerUnreachable, false);
    }

    QPointer<DomainController> guard(this);
    if (scan) {
        scanAllSpaces();
    }
    if (guard && changed && state == Vfs::HostState::Online) {
        startSpace(spaceId);
    }
}

bool DomainController::endSignOutIfOver()
{
    if (!_signedOutDisconnected || _shutDown || anySpaceSignedOut()) {
        return false;
    }
    // the last signed-out Space left that state, whatever it is now (paused, offline), or was detached: the domain comes back
    _signedOutDisconnected = false;
    _scanWhenReachable = true;
    qCInfo(lcFpDomain) << "No Space is signed out any more: reconnecting domain" << _domainId;
    const bool reconnected = resolveError(ErrorCode::NotAuthenticated, true);
    // the server's return (later, when signing in passes Offline) doesn't reconnect again
    _reconnectedWhileUnreachable = reconnected && _serverUnreachable;
    return reconnected;
}

bool DomainController::resolveError(ErrorCode code, bool reconnect)
{
    if (!_host || !_domainReady) {
        return false;
    }
    if (_userDisabled) {
        // the system syncs nothing now: setUserEnabled(true) does it
        if (code == ErrorCode::NotAuthenticated) {
            _authResolvePending = true;
        } else {
            _unreachableResolvePending = true;
        }
        return false;
    }
    if (reconnect) {
        _host->reconnectDomain();
        // whatever disconnected it is over
        _signedOutDisconnected = false;
    }
    _host->signalErrorResolved(code);
    return reconnect;
}

bool DomainController::isServerReachable() const
{
    for (auto it = _hostStates.cbegin(); it != _hostStates.cend(); ++it) {
        if (it.value() == Vfs::HostState::Offline || it.value() == Vfs::HostState::SignedOut) {
            return false;
        }
    }
    return true;
}

bool DomainController::anySpaceSignedOut() const
{
    for (auto it = _hostStates.cbegin(); it != _hostStates.cend(); ++it) {
        if (it.value() == Vfs::HostState::SignedOut) {
            return true;
        }
    }
    return false;
}

void DomainController::disconnectForSignOut()
{
    if (_signedOutDisconnected || !_host || !_domainReady || _shutDown) {
        return;
    }
    _signedOutDisconnected = true;
    const QString server = _account ? _account->url().host() : QString();
    qCInfo(lcFpDomain) << "Signed out: disconnecting domain" << _domainId;
    _host->disconnectDomain(tr("Signed out of %1").arg(server), true);
}

void DomainController::scanAllSpaces()
{
    QList<QPointer<SpaceService>> services;
    for (const auto &space : std::as_const(_attached)) {
        services.append(space.service);
    }
    for (const auto &service : std::as_const(services)) {
        if (service) {
            service->requestScan();
        }
    }
}

void DomainController::queryUserEnabled(std::function<void()> done)
{
    QPointer<DomainController> guard(this);
    _host->domainUserEnabled([this, guard, done](const QString &error, bool enabled) {
        if (!guard || _shutDown) {
            return;
        }
        if (!error.isEmpty()) {
            qCWarning(lcFpDomain) << "Could not learn whether the user switched domain" << _domainId << "on:" << error;
        } else {
            setUserEnabled(enabled);
        }
        if (guard) {
            done();
        }
    });
}

void DomainController::setUserEnabled(bool enabled)
{
    if (_shutDown || _userDisabled == !enabled) {
        return;
    }
    _userDisabled = !enabled;
    const QStringList spaceIds = _attached.keys();
    QPointer<DomainController> guard(this);
    if (_userDisabled) {
        qCWarning(lcFpDomain) << "The user switched domain" << _domainId << "off in System Settings: nothing syncs until it is switched on";
        for (const auto &spaceId : spaceIds) {
            if (!guard) {
                return;
            }
            reportUserDisabled(spaceId);
        }
        return;
    }

    qCInfo(lcFpDomain) << "The user switched domain" << _domainId << "on";
    if (_host && _domainReady) {
        // a sign-out keeps it disconnected until the sign-in
        if (!_signedOutDisconnected) {
            _host->reconnectDomain();
        }
        // what was resolved while switched off, unless its cause came back meanwhile (its next end resolves it)
        if (std::exchange(_authResolvePending, false) && !anySpaceSignedOut()) {
            _host->signalErrorResolved(ErrorCode::NotAuthenticated);
        }
        if (std::exchange(_unreachableResolvePending, false) && !_serverUnreachable) {
            _host->signalErrorResolved(ErrorCode::ServerUnreachable);
        }
        _host->signalEnumerator(workingSetId());
    }
    scanAllSpaces();
    for (const auto &spaceId : spaceIds) {
        if (!guard || _userDisabled) {
            return;
        }
        if (!_attached.contains(spaceId)) {
            continue;
        }
        const auto state = _spaceStates.value(spaceId, {Vfs::BackendState::Idle, QString()});
        Q_EMIT spaceStateChanged(spaceId, state.first, state.second);
    }
}

void DomainController::reportSpaceState(const QString &spaceId, Vfs::BackendState state, const QString &message)
{
    _spaceStates.insert(spaceId, {state, message});
    if (_userDisabled) {
        // shown once the user switches the domain on
        return;
    }
    Q_EMIT spaceStateChanged(spaceId, state, message);
}

void DomainController::reportUserDisabled(const QString &spaceId)
{
    Q_EMIT spaceStateChanged(spaceId, Vfs::BackendState::DisabledByUser,
        tr("%1 is switched off in System Settings > General > Login Items & Extensions > File Providers").arg(Theme::instance()->appNameGUI()));
}

void DomainController::onBackendConnected()
{
    // not the place to forget a partial materialised set: this arrives from the ping's reply, possibly after the
    // connection's hello and first batches (hello() clears it)
    QList<QPointer<SpaceService>> services;
    for (const auto &space : std::as_const(_attached)) {
        services.append(space.service);
    }
    for (const auto &service : std::as_const(services)) {
        if (service) {
            service->requestScan();
        }
    }
}

void DomainController::onBackendDisconnected()
{
    qCInfo(lcFpDomain) << "The extension of domain" << _domainId << "disconnected";
    _materialized.clear();
}

void DomainController::onSpacesReady()
{
    QStringList pending;
    for (auto it = _attached.cbegin(); it != _attached.cend(); ++it) {
        if (!it->started && !it->starting) {
            pending.append(it.key());
        }
    }
    QPointer<DomainController> guard(this);
    for (const auto &spaceId : std::as_const(pending)) {
        if (!guard) {
            return;
        }
        startSpace(spaceId);
    }
}

void DomainController::onSpaceChanged(GraphApi::Space *space)
{
    if (!space) {
        return;
    }
    const auto attached = _attached.constFind(space->id());
    if (attached == _attached.cend()) {
        return;
    }
    if (attached->started) {
        attached->service->requestScan();
    } else {
        // the server is heard from again: maybe it answers the start now
        startSpace(space->id());
    }
}

// Routing

QString DomainController::spaceOf(const QString &id)
{
    return _storeOpen ? _store.spaceIdFor(id) : QString();
}

DomainController::Route DomainController::route(const QString &id)
{
    if (!_storeOpen) {
        return {nullptr, {}, makeError(ErrorCode::ServerUnreachable, tr("The File Provider domain is not ready"))};
    }
    if (id == rootContainerId() || id == workingSetId()) {
        return {nullptr, {}, makeError(ErrorCode::NoSuchItem, tr("No such item"))};
    }
    const QString spaceId = spaceOf(id);
    if (spaceId.isEmpty()) {
        return {nullptr, {}, noSuchItem(id)};
    }
    return routeToSpace(spaceId);
}

DomainController::Route DomainController::routeToSpace(const QString &spaceId)
{
    const auto attached = _attached.constFind(spaceId);
    if (attached == _attached.cend()) {
        return {nullptr, spaceId, makeError(ErrorCode::ServerUnreachable, tr("The Space is not available"))};
    }
    if (!attached->started) {
        if (_hostStates.value(spaceId) == Vfs::HostState::SignedOut) {
            // as its service would answer: the user must sign in
            return {nullptr, spaceId, makeError(ErrorCode::NotAuthenticated, tr("Signed out of the account"))};
        }
        return {nullptr, spaceId, makeError(ErrorCode::ServerUnreachable, tr("The Space is not connected to the server yet"))};
    }
    return {attached->service, spaceId, {}};
}

bool DomainController::writableFor(const QString &spaceId) const
{
    const auto attached = _attached.constFind(spaceId);
    return attached != _attached.cend() && attached->service->writable();
}

QList<Item> DomainController::toItems(const QList<StoredItem> &rows) const
{
    QList<Item> items;
    items.reserve(rows.size());
    QHash<QString, bool> writable;
    for (const auto &row : rows) {
        auto it = writable.constFind(row.spaceId);
        if (it == writable.cend()) {
            it = writable.insert(row.spaceId, writableFor(row.spaceId));
        }
        items.append(toItem(row, *it));
    }
    return items;
}

QList<Item> DomainController::rootListing()
{
    QList<Item> items;
    const auto spaces = _store.spaces();
    const auto beingRemoved = spacesBeingRemoved();
    for (const auto &space : spaces) {
        if (space.rootItemId.isEmpty() || (beingRemoved.contains(space.spaceId) && !_drains.contains(space.spaceId))) {
            // a removal a quit interrupted: it goes once the domain is set up
            continue;
        }
        if (const auto row = _store.item(space.rootItemId)) {
            items.append(toItem(*row, writableFor(space.spaceId)));
        }
    }
    return items;
}

// BackendService

void DomainController::hello(qint64 version, const QString &domainIdentifier, HelloCompletion completion)
{
    if (domainIdentifier != _domainId) {
        qCWarning(lcFpDomain) << "Hello from the extension of domain" << domainIdentifier << "on domain" << _domainId;
        completion(makeError(ErrorCode::NotPermitted, tr("This is the backend of domain %1, not %2").arg(_domainId, domainIdentifier)), false, {});
        return;
    }
    const QString appVersion = Version::versionWithBuildNumber().toString();
    if (version != protocolVersion) {
        qCWarning(lcFpDomain) << "The extension speaks protocol" << version << ", we speak" << protocolVersion;
        completion({}, false, appVersion);
        // an older extension is replaced once it exits (it also exits by itself); a newer one waits for an updated app:
        // asking it to exit would only have the system start it again
        if (version < protocolVersion && _host) {
            _host->requestExtensionTermination(
                tr("Protocol version %1 of the extension is older than version %2 of the app").arg(version).arg(protocolVersion));
        }
        return;
    }
    // the extension sends its materialised set again, from the start, right after an accepted hello (and only then)
    _materialized.clear();
    QPointer<DomainController> guard(this);
    completion({}, true, appVersion);
    if (guard && _deliveredSeq == 0 && _host && _domainReady) {
        // what the system has is unknown here (deliver before delete): its next enumerateChanges tells its anchor
        _host->signalEnumerator(workingSetId());
    }
}

void DomainController::itemForIdentifier(const QString &id, ItemCompletion completion)
{
    if (id == rootContainerId()) {
        completion({}, rootContainerItem(_displayName));
        return;
    }
    // a Space root: from its stored row, attached or not
    if (_storeOpen) {
        if (const auto row = _store.item(id); row && row->parentId == rootContainerId()) {
            completion({}, toItem(*row, writableFor(row->spaceId)));
            return;
        }
    }
    const Route target = route(id);
    if (!target.service) {
        completion(target.error, {});
        return;
    }
    target.service->itemForIdentifier(id, std::move(completion));
}

void DomainController::enumerateItems(const QString &containerId, const QByteArray &page, EnumerateItemsCompletion completion)
{
    if (containerId == rootContainerId()) {
        // the stored Space roots, all on one page
        if (!_storeOpen) {
            completion(makeError(ErrorCode::ServerUnreachable, tr("The File Provider domain is not ready")), {}, {});
            return;
        }
        if (!page.isEmpty()) {
            completion(makeError(ErrorCode::PageExpired, tr("Unknown page")), {}, {});
            return;
        }
        completion({}, rootListing(), {});
        return;
    }

    if (containerId == workingSetId()) {
        if (!_storeOpen) {
            completion(makeError(ErrorCode::ServerUnreachable, tr("The File Provider domain is not ready")), {}, {});
            return;
        }
        const QByteArray storeUuid = _store.storeUuid().toUtf8();
        qint64 startSeq = _store.currentSeq();
        QString afterId;
        if (!page.isEmpty()) {
            QByteArray pageStore;
            if (!decodePageToken(page, &pageStore, &startSeq, &afterId) || pageStore != storeUuid) {
                completion(makeError(ErrorCode::PageExpired, tr("The page has expired")), {}, {});
                return;
            }
        }
        auto rows = _store.workingSet(afterId, pageSize + 1);
        const bool more = rows.size() > pageSize;
        if (more) {
            rows.removeLast();
        }
        const QByteArray nextPage = more ? encodePageToken(storeUuid, startSeq, rows.constLast().id) : QByteArray();
        if (!more && _store.currentSeq() != startSeq && _host) {
            // changed while being enumerated: the change feed has the rest
            _host->signalEnumerator(workingSetId());
        }
        if (!more) {
            // read to the end: the system has every item as it was at the first page, the feed brings what came since
            noteDelivered(startSeq);
        }
        completion({}, toItems(rows), nextPage);
        return;
    }

    const Route target = route(containerId);
    if (!target.service) {
        completion(target.error, {}, {});
        return;
    }
    // what the system is given of the folder's children (deliver before delete): an enumeration read to the end gave them as
    // they were when its first page was served, the seq its page tokens carry (each enumeration its own, also when they overlap)
    QPointer<DomainController> guard(this);
    target.service->enumerateItems(containerId, page,
        [this, guard, containerId, page, completion = std::move(completion)](const Error &error, const QList<Item> &items, const QByteArray &nextPage) {
            if (guard && !error && _storeOpen && nextPage.isEmpty()) {
                qint64 start = _store.currentSeq();
                if (!page.isEmpty()) {
                    QByteArray pageStore;
                    QString lastId;
                    if (!decodePageToken(page, &pageStore, &start, &lastId) || pageStore != _store.storeUuid().toUtf8()) {
                        start = -1;
                    }
                }
                if (start > _deliveredSeq && start > _enumeratedSeqs.value(containerId, -1)) {
                    _enumeratedSeqs.insert(containerId, start);
                }
            }
            completion(error, items, nextPage);
        });
}

void DomainController::currentSyncAnchor(const QString &, AnchorCompletion completion)
{
    if (!_storeOpen) {
        completion(makeError(ErrorCode::ServerUnreachable, tr("The File Provider domain is not ready")), {});
        return;
    }
    completion({}, _store.currentAnchor());
}

void DomainController::enumerateChanges(const QString &containerId, const QByteArray &anchor, qint64 limit, EnumerateChangesCompletion completion)
{
    if (containerId != workingSetId()) {
        completion(makeError(ErrorCode::SyncAnchorExpired, tr("Only the working set has changes")), {}, {}, {}, false);
        return;
    }
    if (!_storeOpen) {
        completion(makeError(ErrorCode::ServerUnreachable, tr("The File Provider domain is not ready")), {}, {}, {}, false);
        return;
    }
    const int batchLimit = limit <= 0 ? pageSize : static_cast<int>(std::min<qint64>(limit, std::numeric_limits<int>::max()));
    const ChangeBatch batch = _store.changesSince(anchor, batchLimit);
    if (batch.expired) {
        completion(makeError(ErrorCode::SyncAnchorExpired, tr("The sync anchor has expired")), {}, {}, {}, false);
        return;
    }
    // the system has what its anchor says, and then this batch
    noteDelivered(seqOfAnchor(anchor));
    noteDelivered(seqOfAnchor(batch.newAnchor));
    completion({}, toItems(batch.updated), batch.deletedIds, batch.newAnchor, batch.moreComing);
}

void DomainController::fetchContents(const QString &id, const QByteArray &requestedVersion, int fd, const QString &transferId, ItemCompletion completion)
{
    const Route target = route(id);
    if (!target.service) {
        closeDescriptor(fd);
        completion(target.error, {});
        return;
    }
    target.service->fetchContents(id, requestedVersion, fd, transferId, std::move(completion));
}

void DomainController::createItem(const Item &itemTemplate, quint64 fields, int fd, quint64 options, const QString &transferId, WriteCompletion completion)
{
    // re-created by the system: its deletion (its Space removed, or a folder above deleted) met a local change. Never
    // NoSuchItem (the system would delete it with that change): it stays local, with an error, until it can go somewhere
    const bool deletionConflicted = options & CreateOption::DeletionConflicted;
    const auto keptLocal = [&](const QString &why) {
        qCWarning(lcFpDomain) << "Not creating the re-created" << itemTemplate.name << ":" << why << "- it stays local";
        closeDescriptor(fd);
        const QString message = tr("%1 has local changes, but its folder is gone from the server: it stays on this computer").arg(itemTemplate.name);
        completion({ErrorCode::CannotSynchronize, message, {}}, {}, 0, false);
    };
    if (itemTemplate.parentId == rootContainerId()) {
        if (deletionConflicted) {
            keptLocal(QStringLiteral("its Space is gone"));
            return;
        }
        closeDescriptor(fd);
        completion(makeError(ErrorCode::NotPermitted, tr("Items can only be created inside a Space")), {}, 0, false);
        return;
    }
    const Route target = route(itemTemplate.parentId);
    if (!target.service) {
        if (deletionConflicted && target.error.code == ErrorCode::NoSuchItem) {
            keptLocal(QStringLiteral("its folder is unknown"));
            return;
        }
        closeDescriptor(fd);
        completion(target.error, {}, 0, false);
        return;
    }
    if (!deletionConflicted) {
        // an item kept local: the Space then has something the server never had (see "Removing a Space")
        QPointer<DomainController> guard(this);
        const QString spaceId = target.spaceId;
        target.service->createItem(itemTemplate, fields, fd, options, transferId,
            delivering([this, guard, spaceId, completion = std::move(completion)](const Error &error, const Item &item, quint64 remainingFields, bool fetch) {
                if (guard && error.code == ErrorCode::ExcludedFromSync) {
                    _keptLocal.insert(spaceId);
                }
                completion(error, item, remainingFields, fetch);
            }));
        return;
    }
    // under a live Space: a create like any other (re-uploaded, collision rules apply), but never NoSuchItem
    const QString name = itemTemplate.name;
    target.service->createItem(itemTemplate, fields, fd, options, transferId,
        delivering([name, completion = std::move(completion)](const Error &error, const Item &item, quint64 remainingFields, bool shouldFetchContent) {
            if (error.code == ErrorCode::NoSuchItem) {
                completion({ErrorCode::CannotSynchronize,
                               tr("%1 has local changes, but its folder is gone from the server: it stays on this computer").arg(name), {}},
                    {}, 0, false);
                return;
            }
            completion(error, item, remainingFields, shouldFetchContent);
        }));
}

void DomainController::modifyItem(
    const Item &item, const ItemVersion &baseVersion, quint64 changedFields, int fd, quint64 options, const QString &transferId, WriteCompletion completion)
{
    const auto fail = [&](const Error &error) {
        closeDescriptor(fd);
        completion(error, {}, 0, false);
    };
    if (item.id == rootContainerId()) {
        fail(makeError(ErrorCode::NotPermitted, tr("The root of the domain can't be changed")));
        return;
    }
    Route target = route(item.id);
    if (!target.service && target.error.code == ErrorCode::NoSuchItem && (changedFields & ItemField::Contents) && fd >= 0) {
        // a file the store tombstoned (e.g. moved on the server into a folder nobody listed, which looks like a deletion)
        // with a local edit: its Space saves the edit as one of a deleted file, when the item's folder is still there
        const auto deleted = _store.item(item.id, /*includeDeleted=*/true);
        if (deleted && !deleted->isDir && deleted->parentId != rootContainerId()) {
            QString parentId = (changedFields & ItemField::ParentItemIdentifier) ? item.parentId : deleted->parentId;
            if (spaceOf(parentId) != deleted->spaceId && !(changedFields & ItemField::ParentItemIdentifier)) {
                // the stored folder is gone (a scan moved the item into a folder deleted since): the folder the system has it in
                parentId = item.parentId;
            }
            if (spaceOf(parentId) == deleted->spaceId) {
                qCInfo(lcFpDomain) << "Edit of" << item.id << "which is deleted here: routed to its Space" << deleted->spaceId;
                target = routeToSpace(deleted->spaceId);
            }
        }
    }
    if (!target.service) {
        fail(target.error);
        return;
    }
    if (changedFields & ItemField::ParentItemIdentifier) {
        if (item.parentId == rootContainerId()) {
            // only the Space roots live there, and they stay
            const auto stored = _store.item(item.id);
            if (!stored || stored->parentId != rootContainerId()) {
                fail(makeError(ErrorCode::NotPermitted, tr("Items can only be moved inside a Space")));
                return;
            }
        } else {
            const QString parentSpace = spaceOf(item.parentId);
            if (parentSpace.isEmpty()) {
                // the new parent is missing, not the item moved
                fail(noSuchItem(item.parentId));
                return;
            }
            if (parentSpace != target.spaceId) {
                fail(makeError(ErrorCode::CannotSynchronize, tr("Items can't be moved between Spaces")));
                return;
            }
        }
    }
    target.service->modifyItem(item, baseVersion, changedFields, fd, options, transferId, delivering(std::move(completion)));
}

void DomainController::deleteItem(const QString &id, const ItemVersion &baseVersion, quint64 options, ErrorCompletion completion)
{
    if (id == rootContainerId()) {
        completion(makeError(ErrorCode::NotPermitted, tr("The root of the domain can't be deleted")));
        return;
    }
    const Route target = route(id);
    if (!target.service) {
        completion(target.error);
        return;
    }
    // deliver before delete: the system must not delete, with the item, what it has not been given yet
    if (const QStringList unseen = undelivered(id); !unseen.isEmpty()) {
        const auto row = _store.item(id);
        qCInfo(lcFpDomain) << "Not deleting" << id << ":" << unseen.size() << "of its items were not given to the system yet, e.g." << unseen.constFirst();
        if (_host) {
            _host->signalEnumerator(workingSetId());
        }
        const auto item = row ? std::optional<Item>(toItem(*row, writableFor(row->spaceId))) : std::nullopt;
        completion({ErrorCode::DeletionRejected, tr("%1 changed on the server").arg(row ? row->name : id), item});
        return;
    }
    target.service->deleteItem(id, baseVersion, options, std::move(completion));
}

void DomainController::cancelTransfer(const QString &transferId)
{
    QList<QPointer<SpaceService>> services;
    for (const auto &space : std::as_const(_attached)) {
        services.append(space.service);
    }
    for (const auto &service : std::as_const(services)) {
        if (service) {
            service->cancelTransfer(transferId);
        }
    }
}

void DomainController::materializedItemsChanged(const QStringList &ids, bool isLastBatch, DoneCompletion completion)
{
    for (const auto &id : ids) {
        _materialized.insert(id);
    }
    if (isLastBatch) {
        if (_storeOpen && !_store.setMaterialized(_materialized)) {
            qCWarning(lcFpDomain) << "Could not record the materialised items of domain" << _domainId;
        }
        _materialized.clear();
    }
    completion();
}

void DomainController::performAction(const QString &actionId, const QStringList &itemIds, ErrorCompletion completion)
{
    // one call per Space, in the order the Spaces first appear
    QList<std::pair<SpaceService *, QStringList>> groups;
    QHash<QString, qsizetype> groupOf;
    for (const auto &id : itemIds) {
        const Route target = route(id);
        if (!target.service) {
            completion(target.error);
            return;
        }
        const auto it = groupOf.constFind(target.spaceId);
        if (it == groupOf.cend()) {
            groupOf.insert(target.spaceId, groups.size());
            groups.append({target.service, {id}});
        } else {
            groups[*it].second.append(id);
        }
    }
    if (groups.isEmpty()) {
        completion({});
        return;
    }

    struct Pending
    {
        qsizetype remaining;
        QList<Error> errors;
        ErrorCompletion completion;
    };
    auto pending = std::make_shared<Pending>(Pending{groups.size(), QList<Error>(groups.size()), std::move(completion)});
    QList<std::pair<QPointer<SpaceService>, QStringList>> calls;
    for (const auto &group : std::as_const(groups)) {
        calls.append({group.first, group.second});
    }
    for (qsizetype i = 0; i < calls.size(); ++i) {
        const auto &[service, ids] = calls.at(i);
        const auto done = [pending, i](const Error &error) {
            pending->errors[i] = error;
            if (--pending->remaining > 0) {
                return;
            }
            for (const auto &groupError : std::as_const(pending->errors)) {
                if (groupError) {
                    pending->completion(groupError);
                    return;
                }
            }
            pending->completion({});
        };
        if (!service) {
            done(makeError(ErrorCode::ServerUnreachable, tr("The Space is not available")));
            continue;
        }
        service->performAction(actionId, ids, done);
    }
}

// Deliver before delete

qint64 DomainController::seqOfAnchor(const QByteArray &anchor) const
{
    // "<store uuid>|<change_seq>" (ItemStore)
    const auto bar = anchor.lastIndexOf('|');
    if (bar <= 0 || !_storeOpen || anchor.left(bar) != _store.storeUuid().toUtf8()) {
        return -1;
    }
    bool ok = false;
    const qint64 seq = anchor.mid(bar + 1).toLongLong(&ok);
    return ok ? seq : -1;
}

void DomainController::noteDelivered(qint64 seq)
{
    if (seq <= _deliveredSeq) {
        return;
    }
    _deliveredSeq = seq;
    if (std::any_of(_pendingEvictions.cbegin(), _pendingEvictions.cend(), [seq](const PendingEviction &eviction) { return eviction.seq <= seq; })) {
        // after the reply that delivers the pin changes
        QMetaObject::invokeMethod(this, &DomainController::runDeliveredEvictions, Qt::QueuedConnection);
    }
    for (auto *seqs : {&_repliedSeqs, &_enumeratedSeqs}) {
        for (auto it = seqs->begin(); it != seqs->end();) {
            if (it.value() <= seq) {
                it = seqs->erase(it);
            } else {
                ++it;
            }
        }
    }
}

void DomainController::forgetDelivered()
{
    _deliveredSeq = 0;
    _repliedSeqs.clear();
    _enumeratedSeqs.clear();
    _pendingEvictions.clear();
}

QStringList DomainController::undelivered(const QString &id)
{
    QStringList out;
    if (!_storeOpen) {
        return out;
    }
    for (const auto &row : _store.subtreeChangedAfter(id, _deliveredSeq)) {
        // given as a write's reply, or in an enumeration of its folder since its last change
        if (_repliedSeqs.value(row.id, -1) != row.changeSeq && _enumeratedSeqs.value(row.parentId, -1) < row.changeSeq) {
            out.append(row.id);
        }
    }
    return out;
}

BackendService::WriteCompletion DomainController::delivering(WriteCompletion completion)
{
    QPointer<DomainController> guard(this);
    return [this, guard, completion = std::move(completion)](const Error &error, const Item &item, quint64 remainingFields, bool shouldFetchContent) {
        if (guard && !error && !item.id.isEmpty() && _storeOpen) {
            if (const auto row = _store.item(item.id); row && row->changeSeq > _deliveredSeq) {
                _repliedSeqs.insert(row->id, row->changeSeq);
            }
        }
        completion(error, item, remainingFields, shouldFetchContent);
    };
}

// Pins

std::optional<StoredItem> DomainController::itemAtPath(const QString &spaceId, const QString &relPath)
{
    if (!_storeOpen) {
        return {};
    }
    const auto space = _store.space(spaceId);
    if (!space || space->rootItemId.isEmpty()) {
        return {};
    }
    auto current = _store.item(space->rootItemId);
    for (const auto &segment : relPath.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
        if (!current) {
            break;
        }
        current = _store.childByName(current->id, segment);
    }
    return current;
}

bool DomainController::setPinState(const QString &spaceId, const QString &relPath, PinState state)
{
    if (state != PinState::AlwaysLocal && state != PinState::OnlineOnly && state != PinState::Inherited && state != PinState::Unspecified) {
        return false;
    }
    const auto item = itemAtPath(spaceId, relPath);
    if (!item) {
        qCWarning(lcFpDomain) << "Can't set the pin state of" << relPath << "in Space" << spaceId << ": unknown";
        return false;
    }
    if (state == PinState::OnlineOnly && item->parentId != rootContainerId()) {
        // a folder above keeps it downloaded: the system would download it again at once
        if (const auto above = pinState(spaceId, relPath.section(QLatin1Char('/'), 0, -2, QString::SectionSkipEmpty));
            above && *above == PinState::AlwaysLocal) {
            qCWarning(lcFpDomain) << "Not freeing up" << relPath << "in Space" << spaceId << ": a folder above it is kept downloaded";
            return false;
        }
    }

    // the item takes the state, everything below it inherits it
    const PinState own = state == PinState::AlwaysLocal ? PinState::AlwaysLocal : PinState::Inherited;
    qint64 lastSeq = 0;
    bool ok = true;
    {
        ItemStore::Transaction transaction(_store);
        for (const auto &row : _store.subtreeChangedAfter(item->id, -1)) {
            const PinState pin = row.id == item->id ? own : PinState::Inherited;
            if (row.pin == pin) {
                continue;
            }
            const qint64 seq = _store.setPin(row.id, pin);
            ok = ok && seq >= 0;
            lastSeq = std::max(lastSeq, seq);
        }
        ok = ok && transaction.commit();
    }
    if (!ok) {
        qCWarning(lcFpDomain) << "Could not record the pin state of" << relPath << "in Space" << spaceId;
        return false;
    }
    qCInfo(lcFpDomain) << "Pin state of" << relPath << "in Space" << spaceId << ":" << state;
    if (lastSeq > 0 && _host) {
        // the content policies reach the system through the change feed
        _host->signalEnumerator(workingSetId());
    }
    if (state == PinState::AlwaysLocal && _host) {
        _host->requestDownload(item->id);
    }
    if (state != PinState::OnlineOnly || !_host) {
        return true;
    }

    // free up space: the files the system holds
    QStringList files;
    if (item->isDir) {
        for (const auto &id : _store.materializedDescendants(item->id)) {
            if (const auto row = _store.item(id); row && !row->isDir) {
                files.append(id);
            }
        }
    } else {
        files.append(item->id);
    }
    if (lastSeq > _deliveredSeq) {
        // an unpinned item evicted before the system has its new policy is downloaded again: once it has it
        qCInfo(lcFpDomain) << "Freeing up" << relPath << "once the system has its new pin state";
        _pendingEvictions.append({lastSeq, spaceId, relPath, files});
        return true;
    }
    return evict(spaceId, relPath, files) == 0;
}

int DomainController::evict(const QString &spaceId, const QString &relPath, const QStringList &ids)
{
    struct Evictions
    {
        int pending = 0;
        int failed = 0;
        bool returned = false;
    };
    if (!_host || ids.isEmpty()) {
        return 0;
    }
    auto evictions = std::make_shared<Evictions>();
    evictions->pending = ids.size();
    QPointer<DomainController> guard(this);
    const auto ended = [this, guard, evictions, spaceId, relPath] {
        if (evictions->pending == 0 && evictions->returned && evictions->failed > 0) {
            qCWarning(lcFpDomain) << evictions->failed << "items of" << relPath << "could not be evicted";
            if (guard) {
                Q_EMIT evictionsFailed(spaceId, relPath, evictions->failed);
            }
        }
    };
    for (const auto &id : ids) {
        _host->evictItem(id, [evictions, id, ended](const Error &error) {
            --evictions->pending;
            if (error) {
                ++evictions->failed;
                qCWarning(lcFpDomain) << "Could not evict" << id << ":" << error.message;
            }
            ended();
        });
    }
    evictions->returned = true;
    const int failedAtOnce = evictions->failed;
    ended();
    return failedAtOnce;
}

void DomainController::runDeliveredEvictions()
{
    QList<PendingEviction> due;
    for (auto it = _pendingEvictions.begin(); it != _pendingEvictions.end();) {
        if (it->seq <= _deliveredSeq) {
            due.append(std::move(*it));
            it = _pendingEvictions.erase(it);
        } else {
            ++it;
        }
    }
    QPointer<DomainController> guard(this);
    for (const auto &eviction : std::as_const(due)) {
        if (!guard) {
            return;
        }
        qCInfo(lcFpDomain) << "The system has the new pin state of" << eviction.relPath << ": freeing it up";
        evict(eviction.spaceId, eviction.relPath, eviction.ids);
    }
}

std::optional<PinState> DomainController::pinState(const QString &spaceId, const QString &relPath)
{
    auto current = itemAtPath(spaceId, relPath);
    if (!current) {
        return {};
    }
    QSet<QString> seen;
    while (current && !seen.contains(current->id)) {
        if (current->pin != PinState::Inherited) {
            return current->pin;
        }
        if (current->parentId == rootContainerId()) {
            break;
        }
        seen.insert(current->id);
        current = _store.item(current->parentId);
    }
    return PinState::Unspecified;
}

Vfs::AvailabilityResult DomainController::availability(const QString &spaceId, const QString &relPath)
{
    const auto item = itemAtPath(spaceId, relPath);
    if (!item) {
        return Vfs::AvailabilityError::NoSuchItem;
    }
    return _store.subtreeAvailability(item->id);
}
