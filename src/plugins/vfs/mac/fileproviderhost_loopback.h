// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fileproviderhost.h"

#include <QStringList>

namespace OCC::FileProvider {

/** A host for tests: the domain is a plain directory, and every call is recorded.
 *
 * createFileProviderHost() returns it when OWNCLOUD_FILEPROVIDER_TEST_ROOT is set.
 * The domain root is <test root>/<domainId>/. A domainId that is not a single path
 * component (empty, ".", "..", or containing '/') is refused: addDomain(),
 * domainRootPath() and removeDomain() complete with an error and touch nothing
 * on disk, and rootPath() is empty. Completions are invoked synchronously;
 * connectBackend() emits backendConnected() / backendDisconnected() synchronously.
 *
 * calls() holds one entry per call, in order:
 *   addDomain(<displayName>)            removeDomain(RemoveAll|PreserveDirtyUserData)
 *   domainRootPath()                    connectBackend() / connectBackend(nullptr)
 *   signalEnumerator(<containerId>)     evictItem(<id>)
 *   requestDownload(<id>)               disconnectDomain(<reason>, temporary|permanent)
 *   reconnectDomain()                   signalErrorResolved(<ErrorCode name>)
 *   reportTransferProgress(<transferId>, <completed>, <total>)
 *   waitForChangesBelow(<id>)
 *   requestExtensionTermination(<reason>)
 *   domainUserEnabled()                 openProviderSettings()
 *
 * The domain is enabled by the user unless a test calls setUserEnabled(false).
 */
class LoopbackFileProviderHost : public FileProviderHost
{
    Q_OBJECT

public:
    LoopbackFileProviderHost(const QString &domainId, const QString &testRoot, QObject *parent);
    ~LoopbackFileProviderHost() override;

    void addDomain(const QString &displayName, std::function<void(const QString &error)> completion) override;
    void removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion) override;
    void domainRootPath(std::function<void(const QString &error, const QString &path)> completion) override;
    void domainUserEnabled(std::function<void(const QString &error, bool enabled)> completion) override;
    void openProviderSettings() override;
    void connectBackend(BackendService *backend) override;
    void signalEnumerator(const QString &containerId) override;
    /// Completes with the result of setEvictionResult(): success at once by default.
    void evictItem(const QString &id, std::function<void(const Error &error)> completion) override;
    void requestDownload(const QString &id) override;
    /// Completes at once: with the error of setWaitForChangesError(), empty (success) by default.
    void waitForChangesBelow(const QString &id, std::function<void(const QString &error)> completion) override;
    void disconnectDomain(const QString &reason, bool temporary) override;
    void reconnectDomain() override;
    void signalErrorResolved(ErrorCode code) override;
    void reportTransferProgress(const QString &transferId, qint64 completed, qint64 total) override;
    void requestExtensionTermination(const QString &reason) override;

    /// The recorded calls, see above.
    QStringList calls() const;
    void clearCalls();

    /// The connected backend, for tests that play the extension; nullptr when none.
    BackendService *backend() const;
    /// <test root>/<domainId>/, ending with '/'; empty for a refused domainId.
    QString rootPath() const;
    /// Between a successful addDomain() and removeDomain().
    bool isDomainAdded() const;
    /// The display name of the last addDomain().
    QString displayName() const;

    /** Plays the user switching the domain on or off in System Settings.
     *
     * Emits domainUserEnabledChanged() synchronously when the value changes while the domain is
     * added; before addDomain() the value is only stored. Not recorded in calls().
     */
    void setUserEnabled(bool enabled);

    /// What waitForChangesBelow() completes with from now on (empty: success).
    void setWaitForChangesError(const QString &error);

    /// What evictItem() completes with from now on (no error: success): at once, or from the event loop when async.
    void setEvictionResult(const Error &error, bool async = false);

    /// The name of an error code, as recorded by signalErrorResolved().
    static QString errorCodeName(ErrorCode code);

private:
    QString _domainId;
    QString _rootPath;
    QString _displayName;
    QStringList _calls;
    BackendService *_backend = nullptr;
    bool _domainAdded = false;
    bool _userEnabled = true;
    QString _waitForChangesError;
    Error _evictionError;
    bool _evictionAsync = false;
};

} // namespace OCC::FileProvider
