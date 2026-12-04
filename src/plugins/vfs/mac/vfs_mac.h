// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "common/plugin.h"
#include "common/vfs.h"

#include <QObject>
#include <QPointer>
#include <QUuid>

namespace OCC {

class Account;

namespace FileProvider {
    class DomainController;
}

/** Virtual files through Apple's File Provider.
 *
 * The folder's sync engine and journal stay idle (usesSyncEngine() is false):
 * the Space is served to the File Provider extension of the account's domain,
 * and the user works in filesystemRoot(), not in the folder's local path.
 *
 * start() attaches the folder's Space to the account's DomainController,
 * stop() detaches it and unregisterFolder() removes it (DomainController::removeSpace(): drained while
 * other Spaces stay, else with the domain, PreserveDirtyUserData). preservedUserDataLocation() forwards where
 * the system kept unsynced files (DomainController::userDataPreserved()), from start() on, also after stop()
 * and unregisterFolder(); lastPreservedUserDataLocation() keeps it for the account.
 * Nothing is emitted for a start that stop() overtook.
 *
 * Pins: setPinState(), pinState() and availability() take a path relative to the Space's root and
 * resolve it by name through the account's item store (DomainController::setPinState()); they fail
 * (false, none, NoSuchItem) before start(). evictionsFailed() forwards the Space's
 * DomainController::evictionsFailed() until stop(). started() needs no server: the Space
 * connects in the background and reports Offline through backendStateChanged()
 * while it can't, and DisabledByUser while the user has switched the domain off
 * (openProviderSettings() shows where to switch it on).
 *
 * Two read-only properties are for callers that can't see this class (Folder,
 * and tests of folders FolderMan created): backendStateMessage, the message of
 * the last backendStateChanged() (vfs.h's signal has none), and hostState, the
 * state the folder pushed last.
 */
class VfsMac : public Vfs
{
    Q_OBJECT
    Q_PROPERTY(QString backendStateMessage READ backendStateMessage)
    Q_PROPERTY(OCC::Vfs::HostState hostState READ hostState)

public:
    explicit VfsMac(QObject *parent = nullptr);
    ~VfsMac() override;

    Mode mode() const override;
    bool usesSyncEngine() const override;
    QString filesystemRoot() const override;
    void setHostState(HostState state) override;
    /// Forwards to the domain's host; does nothing before start().
    void openProviderSettings() override;
    /// The newest OCC::FileProviderPreservedData entry of the account of the last start(); empty before the first.
    QString lastPreservedUserDataLocation() const override;
    /// DomainController::resumeOrphanedRemovals()
    void resumeInterruptedRemovals(Account *account) override;

    /// Explains the last backendStateChanged(): why the Space is Offline, in Error or DisabledByUser; empty otherwise.
    QString backendStateMessage() const;
    /// The state pushed last with setHostState(); Online before the first.
    HostState hostState() const;

    void stop() override;
    void unregisterFolder() override;

    bool socketApiPinStateActionsShown() const override;

    Result<void, QString> createPlaceholder(const SyncFileItem &) override;

    bool needsMetadataUpdate(const SyncFileItem &) override;
    bool isDehydratedPlaceholder(const QString &) override;
    bool statTypeVirtualFile(csync_file_stat_t *, void *) override;

    bool setPinState(const QString &, PinState) override;
    Optional<PinState> pinState(const QString &) override;
    AvailabilityResult availability(const QString &) override;

    /** The account's FileProvider::DomainController since start(), else nullptr.
     *
     * For tests of folders that FolderMan created: their VfsMac lives in the plugin module, whose
     * classes are not the test's, so the test finds the controller through the meta-object system.
     */
    Q_INVOKABLE QObject *domainController() const;

public Q_SLOTS:
    void onFileStatusChanged(const QString &, SyncFileStatus) override;

protected:
    Result<ConvertToPlaceholderResult, QString> updateMetadata(const SyncFileItem &, const QString &, const QString &) override;
    void startImpl(const VfsSetupParams &params) override;

private:
    /// Forwards the controller's DomainController::userDataPreserved() as preservedUserDataLocation() (once per controller).
    void connectPreservedData(FileProvider::DomainController *controller);

    QPointer<FileProvider::DomainController> _controller;
    QPointer<Account> _account;
    /// the account of the last start(), also once it is gone
    QUuid _accountUuid;
    QString _spaceId;
    QString _filesystemRoot;
    HostState _hostState = HostState::Online;
    /// stop() ran since the last start(): setHostState() only records the state
    bool _stopped = false;
    QString _backendStateMessage;
    /// Identifies the current start(); stop() moves it on, so an overtaken attach completes silently.
    quint64 _startGeneration = 0;
};

} // namespace OCC
