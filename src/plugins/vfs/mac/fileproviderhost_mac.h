// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fileproviderhost.h"

#include <chrono>
#include <functional>
#include <memory>

namespace OCC::FileProvider {

/** The real host: one NSFileProviderDomain, and the XPC connection to its extension.
 *
 * Domains are added, listed and removed with NSFileProviderManager. The
 * connection to the extension's service OCFPServiceName(extension bundle id)
 * comes from -[NSFileProviderManager getServiceWithName:itemIdentifier:] on
 * the root container; if that fails, from the user-visible root URL
 * (getFileProviderServicesForItemAtURL, inside start/stopAccessingSecurityScopedResource).
 * The peer is pinned to OC_FP_TEAM_ID and the extension's bundle id (not
 * pinned, with a warning, when the team is empty: ad hoc builds). The first
 * message is a ping, which establishes the connection; backendConnected() is
 * emitted on its reply. An attempt that hasn't got its ping reply within 10 s
 * of starting (obtaining the connection included) fails.
 *
 * Dialling follows FileProviderHost::connectBackend(): triggers are
 * connectBackend(), the bell (the Darwin notification OCFPBellName(OC_FP_APP_GROUP))
 * and reconnectDomain(); at most 3 attempts per trigger, 1 s and 2 s apart.
 *
 * Signals are emitted as the last step of the method that emits them, but
 * synchronously: a slot must not delete the host (use deleteLater()).
 *
 * Constructing it touches no system API; that starts with addDomain() or connectBackend().
 *
 * A domainId that is not a single path component (empty, ".", "..", or
 * containing '/') is refused before any system call: addDomain(),
 * removeDomain(), domainRootPath() and every dial complete with an error.
 */
class MacFileProviderHost : public FileProviderHost
{
    Q_OBJECT

public:
    /// domainId: the account uuid without braces.
    MacFileProviderHost(const QString &domainId, QObject *parent);
    ~MacFileProviderHost() override;

    void addDomain(const QString &displayName, std::function<void(const QString &error)> completion) override;
    void removeDomain(RemovalMode mode, std::function<void(const QString &error, const QString &preservedPath)> completion) override;
    void domainRootPath(std::function<void(const QString &error, const QString &path)> completion) override;
    void connectBackend(BackendService *backend) override;
    void signalEnumerator(const QString &containerId) override;
    void evictItem(const QString &id, std::function<void(const Error &error)> completion) override;
    void requestDownload(const QString &id) override;
    void disconnectDomain(const QString &reason, bool temporary) override;
    void reconnectDomain() override;
    void signalErrorResolved(ErrorCode code) override;
    void reportTransferProgress(const QString &transferId, qint64 completed, qint64 total) override;
    void requestExtensionTermination(const QString &reason) override;

private:
    struct Private;

    /// Starts a trigger's attempts unless connected, removed, without a backend, or already dialling (coalesced).
    void trigger(const char *why);
    /// One attempt of the current trigger.
    void attemptDial();
    /// The attempt of generation failed: drop its connection, retry after the backoff or stop.
    void attemptFailed(quint64 generation, const QString &why);
    /// The connection of generation was interrupted, invalidated or refused the ping.
    void connectionLost(quint64 generation, const char *how);
    /// Invalidates the connection, cancels the attempt in flight; emits backendDisconnected() last if it was established.
    void dropConnection();

    std::unique_ptr<Private> d;
};

} // namespace OCC::FileProvider

#ifdef __OBJC__
@class NSError;
@class NSXPCConnection;

namespace OCC::FileProvider {

/// Test seam for MacFileProviderHost. The defaults are the real system.
struct MacFileProviderHostSeam
{
    /// A connection, or nil and an error; may be called on any thread. route names the way the connection was obtained, for the log.
    using ConnectionDone = std::function<void(NSXPCConnection *connection, NSError *error, const char *route)>;

    /// Replaces the service lookup through NSFileProviderManager; empty: the system's.
    std::function<void(ConnectionDone done)> obtainConnection;
    /// Replaces OCFPBellName(OC_FP_APP_GROUP); empty: that.
    QString bellName;
    /// The watchdog of one attempt: obtaining the connection plus its ping reply.
    std::chrono::milliseconds attemptTimeout = std::chrono::seconds(10);
};

/// Main thread only; applies to dials and bell registrations made afterwards. Pass {} to restore the defaults.
void setMacFileProviderHostSeam(MacFileProviderHostSeam seam);

} // namespace OCC::FileProvider
#endif
