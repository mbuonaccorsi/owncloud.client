// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "vfs_mac.h"

#include "account.h"
#include "syncfileitem.h"

#include <QDir>
#include <QLoggingCategory>

using namespace OCC;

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
}

void VfsMac::stop() { }

void VfsMac::unregisterFolder() { }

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

bool VfsMac::setPinState(const QString &, PinState)
{
    return false;
}

Optional<PinState> VfsMac::pinState(const QString &)
{
    return {};
}

Vfs::AvailabilityResult VfsMac::availability(const QString &)
{
    return AvailabilityError::NoSuchItem;
}

void VfsMac::startImpl(const VfsSetupParams &params)
{
    // Unit tests run without the File Provider: a plain directory stands in for the domain.
    const QString testRoot = qEnvironmentVariable("OWNCLOUD_FILEPROVIDER_TEST_ROOT");
    if (!testRoot.isEmpty() && params.account) {
        const QString accountUuid = params.account->uuid().toString(QUuid::WithoutBraces);
        const QString root = QDir::cleanPath(QDir(testRoot).filePath(accountUuid + QLatin1Char('/') + params.folderDisplayName));
        if (!QDir().mkpath(root)) {
            Q_EMIT error(tr("Could not create the directory %1").arg(root));
            return;
        }
        _filesystemRoot = root + QLatin1Char('/');
        qCInfo(lcVfsMac) << "Test root for" << params.spaceId << "at" << _filesystemRoot;
        Q_EMIT started();
        return;
    }

    Q_EMIT error(tr("File Provider backend not available in this build"));
}

Result<Vfs::ConvertToPlaceholderResult, QString> VfsMac::updateMetadata(const SyncFileItem &, const QString &, const QString &)
{
    return { ConvertToPlaceholderResult::Ok };
}

void VfsMac::onFileStatusChanged(const QString &, SyncFileStatus)
{
}
