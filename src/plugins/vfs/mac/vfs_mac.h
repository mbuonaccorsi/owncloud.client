// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include "common/plugin.h"
#include "common/vfs.h"

#include <QObject>
#include <QPointer>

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
 * stop() detaches it and unregisterFolder() removes it. Nothing is emitted
 * for a start that stop() overtook. started() needs no server: the Space
 * connects in the background and reports Offline through backendStateChanged()
 * while it can't.
 */
class VfsMac : public Vfs
{
    Q_OBJECT

public:
    explicit VfsMac(QObject *parent = nullptr);
    ~VfsMac() override;

    Mode mode() const override;
    bool usesSyncEngine() const override;
    QString filesystemRoot() const override;
    void setHostState(HostState state) override;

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
    QPointer<FileProvider::DomainController> _controller;
    QPointer<Account> _account;
    QString _spaceId;
    QString _filesystemRoot;
    HostState _hostState = HostState::Online;
    /// Identifies the current start(); stop() moves it on, so an overtaken attach completes silently.
    quint64 _startGeneration = 0;
};

} // namespace OCC
