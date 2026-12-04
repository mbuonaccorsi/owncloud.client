// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "vfs_mac.h"

#include "domaincontroller.h"
#include "fileproviderhost.h"

#include "account.h"
#include "common/fileproviderpreserveddata.h"
#include "configfile.h"
#include "syncfileitem.h"

#include <QLoggingCategory>

using namespace OCC;
using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcVfsMac, "plugins.vfs.mac", QtInfoMsg)

VfsMac::VfsMac(QObject *parent)
    : Vfs(parent)
{
}

VfsMac::~VfsMac() = default;

Vfs::Mode VfsMac::mode() const
{
    return Vfs::MacFileProvider;
}

bool VfsMac::usesSyncEngine() const
{
    return false;
}

QString VfsMac::filesystemRoot() const
{
    return _filesystemRoot;
}

void VfsMac::setHostState(HostState state)
{
    _hostState = state;
    // after stop() the Space is not the folder's any more: the next start() passes the state on
    if (_controller && !_spaceId.isEmpty() && !_stopped) {
        _controller->setHostState(_spaceId, state);
    }
}

void VfsMac::openProviderSettings()
{
    if (!_controller || !_controller->host()) {
        qCWarning(lcVfsMac) << "Can't show the File Provider settings: Space" << _spaceId << "isn't started";
        return;
    }
    _controller->host()->openProviderSettings();
}

QString VfsMac::lastPreservedUserDataLocation() const
{
    if (_accountUuid.isNull()) {
        return {};
    }
    auto settings = ConfigFile::makeQSettings();
    const auto entries = FileProviderPreservedData::list(settings, _accountUuid);
    return entries.isEmpty() ? QString() : entries.constLast().path;
}

void VfsMac::resumeInterruptedRemovals(Account *account)
{
    DomainController::resumeOrphanedRemovals(account);
}

QString VfsMac::backendStateMessage() const
{
    return _backendStateMessage;
}

Vfs::HostState VfsMac::hostState() const
{
    return _hostState;
}

void VfsMac::stop()
{
    ++_startGeneration;
    _stopped = true;
    if (_controller) {
        disconnect(_controller, nullptr, this, nullptr);
        // the removal that may follow keeps unsynced files: where, the user is told
        connectPreservedData(_controller);
        _controller->detachSpace(_spaceId);
    }
}

void VfsMac::unregisterFolder()
{
    ++_startGeneration;
    if (_controller) {
        disconnect(_controller, nullptr, this, nullptr);
    }
    // the account's current controller: the one this started with may have shut down (its Space row must go all the same)
    DomainController *controller = _account ? DomainController::forAccount(_account) : _controller.data();
    if (controller && !_spaceId.isEmpty()) {
        connectPreservedData(controller);
        controller->removeSpace(_spaceId, {});
    }
    _controller = nullptr;
    _account = nullptr;
}

void VfsMac::connectPreservedData(DomainController *controller)
{
    connect(controller, &DomainController::userDataPreserved, this, &Vfs::preservedUserDataLocation, Qt::UniqueConnection);
}

bool VfsMac::socketApiPinStateActionsShown() const
{
    return false;
}

Result<void, QString> VfsMac::createPlaceholder(const SyncFileItem &)
{
    return {};
}

bool VfsMac::needsMetadataUpdate(const SyncFileItem &)
{
    return false;
}

bool VfsMac::isDehydratedPlaceholder(const QString &)
{
    return false;
}

bool VfsMac::statTypeVirtualFile(csync_file_stat_t *, void *)
{
    return false;
}

bool VfsMac::setPinState(const QString &relFilePath, PinState state)
{
    if (!_controller || _spaceId.isEmpty()) {
        qCWarning(lcVfsMac) << "Can't set the pin state of" << relFilePath << ": Space" << _spaceId << "isn't started";
        return false;
    }
    return _controller->setPinState(_spaceId, relFilePath, state);
}

Optional<PinState> VfsMac::pinState(const QString &relFilePath)
{
    if (!_controller || _spaceId.isEmpty()) {
        return {};
    }
    if (const auto state = _controller->pinState(_spaceId, relFilePath)) {
        return *state;
    }
    return {};
}

Vfs::AvailabilityResult VfsMac::availability(const QString &folderPath)
{
    if (!_controller || _spaceId.isEmpty()) {
        return AvailabilityError::NoSuchItem;
    }
    return _controller->availability(_spaceId, folderPath);
}

QObject *VfsMac::domainController() const
{
    return _controller.data();
}

void VfsMac::startImpl(const VfsSetupParams &params)
{
    auto *controller = DomainController::forAccount(params.account);
    if (!controller) {
        Q_EMIT error(tr("The folder has no account"));
        return;
    }
    // start() may run again: one connection only
    if (_controller) {
        disconnect(_controller, nullptr, this, nullptr);
    }
    _controller = controller;
    _account = params.account;
    _accountUuid = params.account->uuid();
    _spaceId = params.spaceId;
    _stopped = false;

    connectPreservedData(controller);
    connect(controller, &DomainController::spaceStateChanged, this, [this](const QString &spaceId, Vfs::BackendState state, const QString &message) {
        if (spaceId != _spaceId) {
            return;
        }
        qCDebug(lcVfsMac) << "Space" << spaceId << "backend state" << state << message;
        _backendStateMessage = message;
        Q_EMIT backendStateChanged(state);
    });
    connect(controller, &DomainController::evictionsFailed, this, [this](const QString &spaceId, const QString &relPath, int count) {
        if (spaceId == _spaceId) {
            Q_EMIT evictionsFailed(relPath, count);
        }
    });
    // the state pushed before start() reaches the Space's backend when it is created
    if (_hostState != HostState::Online) {
        controller->setHostState(_spaceId, _hostState);
    }

    const quint64 generation = ++_startGeneration;
    QPointer<VfsMac> guard(this);
    controller->attachSpace(params, [this, guard, generation](const QString &errorMessage, const QString &filesystemRoot) {
        if (!guard || generation != _startGeneration) {
            return;
        }
        if (!errorMessage.isEmpty()) {
            qCWarning(lcVfsMac) << "Could not start Space" << _spaceId << ":" << errorMessage;
            Q_EMIT error(errorMessage);
            return;
        }
        _filesystemRoot = filesystemRoot;
        qCInfo(lcVfsMac) << "Space" << _spaceId << "at" << _filesystemRoot;
        Q_EMIT started();
    });
}

Result<Vfs::ConvertToPlaceholderResult, QString> VfsMac::updateMetadata(const SyncFileItem &, const QString &, const QString &)
{
    return { ConvertToPlaceholderResult::Ok };
}

void VfsMac::onFileStatusChanged(const QString &, SyncFileStatus)
{
}
