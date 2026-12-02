/*
 * Copyright (C) Lisa Reese <lisa.reese@kiteworks.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 * or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 * for more details.
 */

#pragma once

#include "folder.h"
#include "folderman.h"
#include "gui/owncloudguilib.h"

#include <QElapsedTimer>
#include <QHash>
#include <QMessageBox>
#include <QObject>
#include <QPointer>
#include <QUuid>

#include <chrono>
#include <optional>

class QAction;

namespace OCC {

class AccountFoldersView;
class AccountState;
class FolderModelController;
class AccountModalWidget;
class ColorManager;

/**
 * The account's list of folders (Spaces) and what goes with it in AccountFoldersView.
 *
 * File Provider folders (Vfs::MacFileProvider) get, besides the common actions:
 * - the notice and the action "Open System Settings" while the user has switched the account's provider off
 *   (Folder::backendState() is Vfs::BackendState::DisabledByUser);
 * - "Always keep downloaded" and "Free up space" for the Space's root (Vfs::setPinState()), with its availability
 *   (Vfs::availability()); a refusal, and downloads that could not be removed (Vfs::evictionsFailed()), are reported
 *   in a message;
 * - a notice for each place the system kept unsynced files when File Provider data was removed
 *   (FolderMan::preservedUserData()): this account's, and those of accounts that were removed, until dismissed.
 * The messages of the pin actions are opened without blocking (QMessageBox::open()) on the view. The availability walks the
 * Space's items in the store: it is cached for availabilityCacheTime, and dropped on the folder's state changes and the
 * pin actions.
 */
class OWNCLOUDGUI_EXPORT AccountFoldersController : public QObject
{
    Q_OBJECT
public:
    explicit AccountFoldersController(AccountState *state, AccountFoldersView *view, QObject *parent);

    /// How long the availability shown for a Space is reused (about 65 ms for 50,000 items in a debug build)
    static std::chrono::milliseconds availabilityCacheTime;

signals:
    void removeFolderFromGui(OCC::Folder *f);
    void requestAddFolder(QUuid accountId);

    void requestAccountModalWidget(OCC::AccountModalWidget *widget);

protected:
    void onUnsyncedSpaceCountChanged(const QUuid &accountId, int unsyncedSpaceCount, int totalSpaceCount);
    void onAddFolder();
    void onVirtualFilesSwitch();

private:
    QPointer<AccountState> _accountState;
    QUuid _accountId;
    QPointer<Folder> _currentFolder = nullptr;
    AccountFoldersView *_view = nullptr;
    FolderModelController *_modelController = nullptr;

    void buildMenuActions();

    void updateActions();
    void updateVirtualFilesSwitch();
    void showVirtualFilesSwitchResult(FolderMan::VirtualFilesSwitch direction, const FolderMan::VirtualFilesSwitchResult &result);
    void updateProviderSettingsNotice();
    Folder *firstFolderDisabledByUser() const;
    bool isAccountFolder(Folder *folder) const;

    void updatePreservedDataNotices();
    void onShowPreservedData(const QString &path);
    void onDismissPreservedData(const QUuid &accountId, const QString &path);

    void onEvictionsFailed(OCC::Folder *folder, const QString &relFilePath, int count);
    void showEvictionsFailed(Folder *folder, const QString &relFilePath, int count);
    /// Non-blocking: the pin actions' results may arrive from the plugin's callbacks
    void showMessage(QMessageBox::Icon icon, const QString &title, const QString &text, const QString &objectName);
    // set while onFreeUpSpace() waits for Vfs::setPinState(): evictions failing meanwhile are reported with its result
    QPointer<Folder> _freeingUpSpace;
    int _evictionsFailedWhileFreeingUp = 0;

    /// Vfs::availability("") of a File Provider folder, cached (see availabilityCacheTime); none while unknown
    std::optional<VfsItemAvailability> spaceAvailability(Folder *folder);
    struct CachedAvailability
    {
        std::optional<VfsItemAvailability> value;
        QElapsedTimer age;
    };
    /// by folder id
    QHash<QByteArray, CachedAvailability> _availabilityCache;

    // menu actions:
    QAction *_showInSystemFolder = nullptr;
    QAction *_showInBrowser = nullptr;
    QAction *_forceSync = nullptr;
    QAction *_pauseSync = nullptr;
    QAction *_removeSync = nullptr;
    QAction *_chooseSync = nullptr;
    QAction *_enableVfs = nullptr;
    QAction *_openProviderSettings = nullptr;
    QAction *_pinSeparator = nullptr;
    QAction *_availability = nullptr;
    QAction *_keepDownloaded = nullptr;
    QAction *_freeUpSpace = nullptr;

    void onFolderChanged(OCC::Folder *folder);

    void onShowInSystemFolder();
    void onShowInBrowser();
    void onForceSync();
    void onTogglePauseSync();
    void onRemoveSync();
    void onChooseSync();
    void onEnableVfs();
    void onOpenProviderSettings();
    void onOpenProviderSettingsFromNotice();
    void onKeepDownloaded();
    void onFreeUpSpace();
};
}
