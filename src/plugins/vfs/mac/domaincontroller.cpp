// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "domaincontroller.h"

#include "fileproviderhost.h"
#include "itemconversion.h"
#include "offlinespaceservice.h"

#include "account.h"
#include "common/version.h"
#include "libsync/graphapi/space.h"
#include "libsync/graphapi/spacesmanager.h"
#include "theme.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>

#include <limits>

#include <unistd.h>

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

/** createFileProviderHost(), unless the app can't have a File Provider domain.
 *
 * The system finds the extension through the app bundle that adds the domain; a process
 * without the extension in its bundle (the unit tests) gets no real host, so it never
 * calls NSFileProviderManager.
 */
FileProviderHost *defaultHost(const QString &domainId, QObject *parent)
{
    if (!qEnvironmentVariableIsEmpty("OWNCLOUD_FILEPROVIDER_TEST_ROOT")) {
        qCWarning(lcFpDomain) << "OWNCLOUD_FILEPROVIDER_TEST_ROOT is set: domain" << domainId << "is a plain directory, not a File Provider domain";
        return createFileProviderHost(domainId, parent);
    }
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

/// The comparison key of folder names: Finder's default volume format ignores case and normalisation.
QString folderNameKey(const QString &name)
{
    return name.normalized(QString::NormalizationForm_C).toCaseFolded();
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

} // namespace

DomainController::DomainController(Account *account)
    : QObject(nullptr)
    , _account(account)
    , _accountUuid(account->uuid())
    , _domainId(account->uuid().toString(QUuid::WithoutBraces))
{
    if (auto *spaces = account->spacesManager()) {
        connect(spaces, &GraphApi::SpacesManager::spaceChanged, this, &DomainController::onSpaceChanged);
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
    _queue.append({++_nextTicket, params.spaceId, params.baseUrl(), params.folderDisplayName, std::move(completion)});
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
    for (const auto &attach : std::as_const(failed)) {
        if (attach.completion) {
            attach.completion(error, {});
        }
    }
    processQueue();
}

void DomainController::setupDomain()
{
    if (!_account) {
        failAll(tr("The account is gone"));
        return;
    }
    if (!_host) {
        const auto &factory = hostFactory();
        _host = factory ? factory(_domainId, this) : defaultHost(_domainId, this);
        if (!_host) {
            failAll(tr("File Provider backend not available in this build"));
            return;
        }
        connect(_host, &FileProviderHost::backendConnected, this, &DomainController::onBackendConnected);
        connect(
            _host, &FileProviderHost::backendDisconnected, this, [this] { qCInfo(lcFpDomain) << "The extension of domain" << _domainId << "disconnected"; });
    }
    if (!_storeOpen) {
        const QString dir = accountDataDir(_accountUuid);
        if (!QDir().mkpath(dir)) {
            failAll(tr("Could not create the directory %1").arg(dir));
            return;
        }
        // an error leaves the file alone: it may hold the only record of the domain's items
        const auto opened = _store.open(dir + QStringLiteral("items.db"));
        if (!opened) {
            failAll(tr("Could not open the File Provider item store: %1").arg(opened.error()));
            return;
        }
        _storeOpen = true;
        _freshStorePendingSignal = _store.isFresh();
        if (_store.isFresh()) {
            qCInfo(lcFpDomain) << "New item store for domain" << _domainId << "- the Spaces are recorded again as they attach";
        }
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
            _domainReady = true;
            qCInfo(lcFpDomain) << "Domain" << _domainId << _displayName << "at" << _domainRoot;
            _host->connectBackend(this);
            if (!_current) {
                return;
            }
            if (_current->cancelled) {
                finishCurrent(tr("The Space %1 was detached").arg(_current->spaceId), {});
                return;
            }
            attachCurrent();
        });
    });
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
            taken.insert(folderNameKey(row.folderName));
        }
    }
    QString candidate = base;
    for (int n = 2; taken.contains(folderNameKey(candidate)); ++n) {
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
    const quint64 ticket = _current->ticket;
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
    SpaceService *service = factory ? factory(_account.data(), row, &_store, _host, this) : new OfflineSpaceService(row, this);
    if (!service) {
        finishCurrent(tr("Could not create the backend of Space %1").arg(spaceId), {});
        return;
    }
    connect(service, &SpaceService::stateChanged, this,
        [this, spaceId](Vfs::BackendState state, const QString &message) { Q_EMIT spaceStateChanged(spaceId, state, message); });
    const auto hostState = _hostStates.constFind(spaceId);
    if (hostState != _hostStates.cend()) {
        service->setHostState(*hostState);
    }

    _starting = service;
    const qint64 seqBefore = _store.currentSeq();
    const QString folderName = row.folderName;
    QPointer<DomainController> guard(this);
    QPointer<SpaceService> serviceGuard(service);
    service->start([this, guard, serviceGuard, ticket, spaceId, folderName, seqBefore](const Error &error, const Item &rootItem) {
        if (!guard) {
            return;
        }
        if (_starting == serviceGuard) {
            _starting = nullptr;
        }
        const bool isCurrent = _current && _current->ticket == ticket;
        if (error || !isCurrent || _current->cancelled || _shutDown) {
            // not deleted here: we are inside its completion
            if (serviceGuard) {
                serviceGuard->disconnect(this);
                serviceGuard->deleteLater();
            }
            if (!isCurrent || _shutDown) {
                return;
            }
            if (_current->cancelled) {
                finishCurrent(tr("The Space %1 was detached").arg(spaceId), {});
            } else {
                finishCurrent(error.message.isEmpty() ? tr("Could not start the Space %1").arg(spaceId) : error.message, {});
            }
            return;
        }

        _attached.insert(spaceId, {serviceGuard.data(), folderName, rootItem});
        // the Space's root row is new or changed, or the store is new and the system's anchors are foreign
        if (_store.currentSeq() != seqBefore || _freshStorePendingSignal) {
            _freshStorePendingSignal = false;
            _host->signalEnumerator(workingSetId());
        }
        serviceGuard->requestScan();
        finishCurrent({}, filesystemRootFor(folderName));
    });
}

void DomainController::detachSpace(const QString &spaceId)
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

    if (_current && _current->spaceId == spaceId && !_current->cancelled) {
        _current->cancelled = true;
        // its start() completes with ServerUnreachable, which finishes the attach
        if (QPointer<SpaceService> starting = _starting) {
            starting->stop();
        }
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

    detachSpace(spaceId);
    if (_shutDown) {
        done();
        return;
    }
    if (!_storeOpen) {
        // the domain was never set up: no rows, nothing to remove
        if (!_current && _queue.isEmpty() && _attached.isEmpty()) {
            retire();
        }
        done();
        return;
    }

    if (!_store.removeSpace(spaceId)) {
        qCWarning(lcFpDomain) << "Could not remove Space" << spaceId << "from the item store";
    }
    if (_host) {
        _host->signalEnumerator(workingSetId());
    }
    qCInfo(lcFpDomain) << "Removed Space" << spaceId;
    if (!_store.spaces().isEmpty() || _current || !_queue.isEmpty() || !_attached.isEmpty()) {
        done();
        return;
    }

    // the last Space: the domain goes
    _busy = true;
    _domainReady = false;
    if (!_host) {
        closeStoreAndDeleteFiles();
        _busy = false;
        retire();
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
        }
        _host->connectBackend(nullptr);
        closeStoreAndDeleteFiles();
        _busy = false;
        if (!_shutDown) {
            if (_queue.isEmpty()) {
                retire();
            } else {
                // attached again while the domain went: set it up anew
                processQueue();
            }
        }
        done();
    });
}

void DomainController::closeStoreAndDeleteFiles()
{
    const QString path = accountDataDir(_accountUuid) + QStringLiteral("items.db");
    _store.close();
    _storeOpen = false;
    _freshStorePendingSignal = false;
    _materialized.clear();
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

    const QPointer<SpaceService> starting = std::exchange(_starting, nullptr);
    failAll(tr("The File Provider domain is shut down"));
    if (starting) {
        starting->disconnect(this);
        starting->stop();
        starting->deleteLater();
    }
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
    retire();
}

void DomainController::setHostState(const QString &spaceId, Vfs::HostState state)
{
    const auto previous = _hostStates.value(spaceId, Vfs::HostState::Online);
    _hostStates.insert(spaceId, state);

    const auto attached = _attached.constFind(spaceId);
    if (attached != _attached.cend()) {
        attached->service->setHostState(state);
    } else if (_starting && _current && _current->spaceId == spaceId) {
        _starting->setHostState(state);
    }

    if (state == Vfs::HostState::Online && previous != Vfs::HostState::Online && _host && _domainReady) {
        _host->reconnectDomain();
        _host->signalErrorResolved(ErrorCode::ServerUnreachable);
    }
}

void DomainController::onBackendConnected()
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

void DomainController::onSpaceChanged(GraphApi::Space *space)
{
    if (!space) {
        return;
    }
    const auto attached = _attached.constFind(space->id());
    if (attached != _attached.cend()) {
        attached->service->requestScan();
    }
}

// Routing

QString DomainController::spaceOf(const QString &id)
{
    if (_storeOpen) {
        const QString spaceId = _store.spaceIdFor(id);
        if (!spaceId.isEmpty()) {
            return spaceId;
        }
    }
    // a root item that is not stored (OfflineSpaceService)
    for (auto it = _attached.cbegin(); it != _attached.cend(); ++it) {
        if (!it->rootItem.id.isEmpty() && it->rootItem.id == id) {
            return it.key();
        }
    }
    return {};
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
        return {nullptr, {}, makeError(ErrorCode::NoSuchItem, tr("No such item"))};
    }
    const auto attached = _attached.constFind(spaceId);
    if (attached == _attached.cend()) {
        return {nullptr, spaceId, makeError(ErrorCode::ServerUnreachable, tr("The Space is not available"))};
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

Item DomainController::rootListingItem(const QString &spaceId, const AttachedSpace &attached)
{
    if (const auto space = _store.space(spaceId); space && !space->rootItemId.isEmpty()) {
        if (const auto row = _store.item(space->rootItemId)) {
            return toItem(*row, attached.service->writable());
        }
    }
    return attached.rootItem;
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
        if (_host) {
            _host->requestExtensionTermination(
                tr("Protocol version %1 of the extension does not match version %2 of the app").arg(version).arg(protocolVersion));
        }
        return;
    }
    completion({}, true, appVersion);
}

void DomainController::itemForIdentifier(const QString &id, ItemCompletion completion)
{
    if (id == rootContainerId()) {
        completion({}, rootContainerItem(_displayName));
        return;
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
        // the attached Spaces, all on one page
        if (!page.isEmpty()) {
            completion(makeError(ErrorCode::PageExpired, tr("Unknown page")), {}, {});
            return;
        }
        QList<Item> items;
        for (auto it = _attached.cbegin(); it != _attached.cend(); ++it) {
            items.append(rootListingItem(it.key(), it.value()));
        }
        completion({}, items, {});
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
        completion({}, toItems(rows), nextPage);
        return;
    }

    const Route target = route(containerId);
    if (!target.service) {
        completion(target.error, {}, {});
        return;
    }
    target.service->enumerateItems(containerId, page, std::move(completion));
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
    if (itemTemplate.parentId == rootContainerId()) {
        closeDescriptor(fd);
        completion(makeError(ErrorCode::NotPermitted, tr("Items can only be created inside a Space")), {}, 0, false);
        return;
    }
    const Route target = route(itemTemplate.parentId);
    if (!target.service) {
        closeDescriptor(fd);
        completion(target.error, {}, 0, false);
        return;
    }
    target.service->createItem(itemTemplate, fields, fd, options, transferId, std::move(completion));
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
    const Route target = route(item.id);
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
                fail(makeError(ErrorCode::NoSuchItem, tr("No such item")));
                return;
            }
            if (parentSpace != target.spaceId) {
                fail(makeError(ErrorCode::CannotSynchronize, tr("Items can't be moved between Spaces")));
                return;
            }
        }
    }
    target.service->modifyItem(item, baseVersion, changedFields, fd, options, transferId, std::move(completion));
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
