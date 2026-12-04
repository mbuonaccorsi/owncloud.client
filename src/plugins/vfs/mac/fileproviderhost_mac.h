// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "fileproviderhost.h"

#include <QStringList>

#include <chrono>
#include <functional>
#include <memory>

namespace OCC::FileProvider {

/** The real host: one NSFileProviderDomain, and the XPC connection to its extension.
 *
 * Domains are added, listed and removed with NSFileProviderManager. Before the
 * first addDomain() of the process, the app's FileProviderExt.appex is
 * registered with `pluginkit -a` (a copy made with ditto stays unknown to
 * fileproviderd until then, and addDomain() fails with FP -2001, underlying
 * -2014). If addDomain() still fails that way, the app has the extension and
 * is installed (in /Applications or ~/Applications), the bundle is registered
 * with `lsregister -f -R`, the extension with `pluginkit -a` again, and
 * addDomain() is retried once. An app with the stock bundle id
 * com.owncloud.desktopclient that isn't installed (a worktree build) registers
 * nothing: that would take over the installed official client's registration.
 * A host destroyed before its addDomain() reaches the system adds nothing. The commands run asynchronously, never blocking the main
 * thread, and are logged.
 *
 * domainUserEnabled() reads NSFileProviderDomain.userEnabled from the system's
 * domain list; after a successful addDomain() the host follows
 * NSFileProviderDomainDidChange and emits domainUserEnabledChanged() on a change.
 * openProviderSettings() calls +[FIFinderSyncController showExtensionManagementInterface]
 * (FinderSync.framework, loaded on first use).
 *
 * The connection to the extension's service OCFPServiceName(extension bundle id)
 * comes from -[NSFileProviderManager getServiceWithName:itemIdentifier:] on
 * the root container. The peer is pinned to OC_FP_TEAM_ID and the extension's bundle id (not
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
 * Construct it while the QCoreApplication exists: completions and signals arriving
 * from system queues are posted to that application, and dropped once its destructor
 * has started.
 *
 * A domainId that is not a single path component (empty, ".", "..", or
 * containing '/') is refused before any system call: addDomain(),
 * removeDomain(), domainRootPath(), domainUserEnabled() and every dial
 * complete with an error.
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
    void domainUserEnabled(std::function<void(const QString &error, bool enabled)> completion) override;
    void openProviderSettings() override;
    void connectBackend(BackendService *backend) override;
    void signalEnumerator(const QString &containerId) override;
    void evictItem(const QString &id, std::function<void(const Error &error)> completion) override;
    void requestDownload(const QString &id) override;
    void waitForChangesBelow(const QString &id, std::function<void(const QString &error)> completion) override;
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
    /// Reading number reading of userEnabled arrived: ignored if a later one was applied, else emits
    /// domainUserEnabledChanged() last if it differs from the previous one.
    void userEnabledRead(quint64 reading, bool enabled);
    /// Reads userEnabled again after NSFileProviderDomainDidChange; one reading at a time, a change during one is read after it.
    void refreshUserEnabled();

    std::unique_ptr<Private> d;
};

/** Posts call to the Qt main thread, from any thread; dropped once the application's destructor has started.
 *
 * For completion handlers of system APIs, which run on other queues and may arrive while or after
 * ~QCoreApplication runs: checking QCoreApplication::instance() and then posting to it races with
 * the destructor. Dropping destroys call on the calling thread. Works for every QCoreApplication
 * created while this code is loaded (a startup function records it).
 */
void postToMainThread(std::function<void()> call);

} // namespace OCC::FileProvider

#ifdef __OBJC__
@class NSError;
@class NSFileProviderDomain;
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

    /// The end of a registration command: its exit code (-1 when it couldn't run, crashed or timed out) and its output.
    using CommandDone = std::function<void(int exitCode, const QString &output)>;
    /// Replaces running pluginkit and lsregister (QProcess); done on the main thread, possibly synchronously.
    std::function<void(const QString &program, const QStringList &arguments, CommandDone done)> runCommand;
    /// Replaces the app bundle (-[NSBundle mainBundle]) whose Contents/PlugIns/FileProviderExt.appex is registered.
    QString appBundlePath;
    /// Replaces /Applications and ~/Applications, where an installed app lies.
    QStringList applicationDirs;
    /// Replaces +[NSFileProviderManager addDomain:completionHandler:]; done may be called on any thread.
    std::function<void(NSFileProviderDomain *domain, std::function<void(NSError *error)> done)> addDomain;
    /// Replaces reading userEnabled from +[NSFileProviderManager getDomainsWithCompletionHandler:]; done may be
    /// called on any thread, found is false when the system doesn't list the domain.
    std::function<void(const QString &domainId, std::function<void(NSError *error, bool found, bool enabled)> done)> readUserEnabled;
    /// Replaces +[FIFinderSyncController showExtensionManagementInterface].
    std::function<void()> openProviderSettings;
    /** Tests only: no code-signing requirement on the connection, whatever OC_FP_TEAM_ID says.
     *
     * The in-process peer of the tests is the test binary, which a branded build's requirement refuses.
     */
    bool skipPeerRequirement = false;
};

/** Main thread only; applies to calls made afterwards. Pass {} to restore the defaults.
 *
 * Also forgets that this process registered the extension, so that the next addDomain()
 * registers it again; don't call it while a registration command runs.
 */
void setMacFileProviderHostSeam(MacFileProviderHostSeam seam);

} // namespace OCC::FileProvider
#endif
