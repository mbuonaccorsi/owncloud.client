// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "fileproviderhost_loopback.h"

#include <QDir>
#include <QLoggingCategory>

#include <utility>

using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcFpLoopback, "plugins.vfs.mac.loopback", QtInfoMsg)

namespace {

/// The domain directory is <test root>/<domainId>/: the id must be exactly one path component.
bool isSinglePathComponent(const QString &domainId)
{
    return !domainId.isEmpty() && domainId != QLatin1String(".") && domainId != QLatin1String("..") && !domainId.contains(QLatin1Char('/'))
        && !domainId.contains(QChar::Null);
}

QString refusedError(const QString &domainId)
{
    return QStringLiteral("Invalid domain id \"%1\"").arg(domainId);
}

} // namespace

LoopbackFileProviderHost::LoopbackFileProviderHost(const QString &domainId, const QString &testRoot, QObject *parent)
    : FileProviderHost(parent)
    , _domainId(domainId)
{
    if (isSinglePathComponent(domainId)) {
        _rootPath = QDir::cleanPath(QDir(testRoot).filePath(domainId)) + QLatin1Char('/');
    } else {
        qCWarning(lcFpLoopback) << "Refusing domain id" << domainId << ": not a single path component";
    }
}

LoopbackFileProviderHost::~LoopbackFileProviderHost() = default;

void LoopbackFileProviderHost::addDomain(const QString &displayName, std::function<void(const QString &error)> completion)
{
    _calls.append(QStringLiteral("addDomain(%1)").arg(displayName));
    if (_rootPath.isEmpty()) {
        completion(refusedError(_domainId));
        return;
    }
    if (!QDir().mkpath(_rootPath)) {
        completion(QStringLiteral("Could not create the directory %1").arg(_rootPath));
        return;
    }
    _displayName = displayName;
    _domainAdded = true;
    qCInfo(lcFpLoopback) << "Domain" << displayName << "at" << _rootPath;
    completion({});
}

void LoopbackFileProviderHost::removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion)
{
    QString modeName;
    switch (mode) {
    case RemovalMode::RemoveAll:
        modeName = QStringLiteral("RemoveAll");
        break;
    case RemovalMode::PreserveDirtyUserData:
        modeName = QStringLiteral("PreserveDirtyUserData");
        break;
    }
    _calls.append(QStringLiteral("removeDomain(%1)").arg(modeName));
    if (_rootPath.isEmpty()) {
        completion(refusedError(_domainId), {});
        return;
    }
    _domainAdded = false;
    // a plain directory has no unsynced data to preserve
    if (!QDir(_rootPath).removeRecursively()) {
        completion(QStringLiteral("Could not remove the directory %1").arg(_rootPath), {});
        return;
    }
    completion({}, {});
}

void LoopbackFileProviderHost::domainRootPath(std::function<void(const QString &error, const QString &path)> completion)
{
    _calls.append(QStringLiteral("domainRootPath()"));
    if (_rootPath.isEmpty()) {
        completion(refusedError(_domainId), {});
        return;
    }
    if (!_domainAdded) {
        completion(QStringLiteral("The domain is not added"), {});
        return;
    }
    completion({}, _rootPath);
}

void LoopbackFileProviderHost::domainUserEnabled(std::function<void(const QString &error, bool enabled)> completion)
{
    _calls.append(QStringLiteral("domainUserEnabled()"));
    if (_rootPath.isEmpty()) {
        completion(refusedError(_domainId), false);
        return;
    }
    if (!_domainAdded) {
        completion(QStringLiteral("The domain is not added"), false);
        return;
    }
    completion({}, _userEnabled);
}

void LoopbackFileProviderHost::openProviderSettings()
{
    _calls.append(QStringLiteral("openProviderSettings()"));
}

void LoopbackFileProviderHost::setUserEnabled(bool enabled)
{
    if (std::exchange(_userEnabled, enabled) == enabled || !_domainAdded) {
        return;
    }
    qCInfo(lcFpLoopback) << "The user switched the domain" << (enabled ? "on" : "off");
    Q_EMIT domainUserEnabledChanged(enabled);
}

void LoopbackFileProviderHost::connectBackend(BackendService *backend)
{
    _calls.append(backend ? QStringLiteral("connectBackend()") : QStringLiteral("connectBackend(nullptr)"));
    const bool wasConnected = _backend;
    _backend = backend;
    if (backend) {
        Q_EMIT backendConnected();
    } else if (wasConnected) {
        Q_EMIT backendDisconnected();
    }
}

void LoopbackFileProviderHost::signalEnumerator(const QString &containerId)
{
    _calls.append(QStringLiteral("signalEnumerator(%1)").arg(containerId));
}

void LoopbackFileProviderHost::evictItem(const QString &id, std::function<void(const Error &error)> completion)
{
    _calls.append(QStringLiteral("evictItem(%1)").arg(id));
    if (_evictionAsync) {
        QMetaObject::invokeMethod(this, [completion = std::move(completion), error = _evictionError] { completion(error); }, Qt::QueuedConnection);
        return;
    }
    completion(_evictionError);
}

void LoopbackFileProviderHost::setEvictionResult(const Error &error, bool async)
{
    _evictionError = error;
    _evictionAsync = async;
}

void LoopbackFileProviderHost::waitForChangesBelow(const QString &id, std::function<void(const QString &error)> completion)
{
    _calls.append(QStringLiteral("waitForChangesBelow(%1)").arg(id));
    completion(_waitForChangesError);
}

void LoopbackFileProviderHost::setWaitForChangesError(const QString &error)
{
    _waitForChangesError = error;
}

void LoopbackFileProviderHost::requestDownload(const QString &id)
{
    _calls.append(QStringLiteral("requestDownload(%1)").arg(id));
}

void LoopbackFileProviderHost::disconnectDomain(const QString &reason, bool temporary)
{
    _calls.append(QStringLiteral("disconnectDomain(%1, %2)").arg(reason, temporary ? QStringLiteral("temporary") : QStringLiteral("permanent")));
}

void LoopbackFileProviderHost::reconnectDomain()
{
    _calls.append(QStringLiteral("reconnectDomain()"));
}

void LoopbackFileProviderHost::signalErrorResolved(ErrorCode code)
{
    _calls.append(QStringLiteral("signalErrorResolved(%1)").arg(errorCodeName(code)));
}

void LoopbackFileProviderHost::reportTransferProgress(const QString &transferId, qint64 completed, qint64 total)
{
    _calls.append(QStringLiteral("reportTransferProgress(%1, %2, %3)").arg(transferId).arg(completed).arg(total));
}

void LoopbackFileProviderHost::requestExtensionTermination(const QString &reason)
{
    _calls.append(QStringLiteral("requestExtensionTermination(%1)").arg(reason));
}

QStringList LoopbackFileProviderHost::calls() const
{
    return _calls;
}

void LoopbackFileProviderHost::clearCalls()
{
    _calls.clear();
}

BackendService *LoopbackFileProviderHost::backend() const
{
    return _backend;
}

QString LoopbackFileProviderHost::rootPath() const
{
    return _rootPath;
}

bool LoopbackFileProviderHost::isDomainAdded() const
{
    return _domainAdded;
}

QString LoopbackFileProviderHost::displayName() const
{
    return _displayName;
}

QString LoopbackFileProviderHost::errorCodeName(ErrorCode code)
{
    switch (code) {
    case ErrorCode::None:
        return QStringLiteral("None");
    case ErrorCode::NoSuchItem:
        return QStringLiteral("NoSuchItem");
    case ErrorCode::ServerUnreachable:
        return QStringLiteral("ServerUnreachable");
    case ErrorCode::NotAuthenticated:
        return QStringLiteral("NotAuthenticated");
    case ErrorCode::SyncAnchorExpired:
        return QStringLiteral("SyncAnchorExpired");
    case ErrorCode::PageExpired:
        return QStringLiteral("PageExpired");
    case ErrorCode::FilenameCollision:
        return QStringLiteral("FilenameCollision");
    case ErrorCode::InsufficientQuota:
        return QStringLiteral("InsufficientQuota");
    case ErrorCode::CannotSynchronize:
        return QStringLiteral("CannotSynchronize");
    case ErrorCode::ExcludedFromSync:
        return QStringLiteral("ExcludedFromSync");
    case ErrorCode::DeletionRejected:
        return QStringLiteral("DeletionRejected");
    case ErrorCode::VersionConflict:
        return QStringLiteral("VersionConflict");
    case ErrorCode::NotPermitted:
        return QStringLiteral("NotPermitted");
    case ErrorCode::Unsupported:
        return QStringLiteral("Unsupported");
    case ErrorCode::Cancelled:
        return QStringLiteral("Cancelled");
    case ErrorCode::DirectoryNotEmpty:
        return QStringLiteral("DirectoryNotEmpty");
    }
    Q_UNREACHABLE();
}
