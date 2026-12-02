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

#include "accountfolderscontroller.h"

#include "accountfoldersview.h"
#include "accountmanager.h"
#include "accountsgui/accountmodalwidget.h"
#include "application.h"
#include "commonstrings.h"
#include "configfile.h"
#include "foldermodelcontroller.h"
#include "mainwindow/colormanager.h"
#include "selectivesyncwidget.h"

#include "guiutility.h"
#include "networkjobs.h"
#include "openfilemanager.h"

#include "theme.h"

#include <QLocale>
#include <QMessageBox>
#include <QtWidgets/qabstractbutton.h>

#include <optional>
#include <utility>

namespace OCC {

Q_LOGGING_CATEGORY(lcAccountFoldersController, "gui.accountfolders.controller", QtInfoMsg)

std::chrono::milliseconds AccountFoldersController::availabilityCacheTime = std::chrono::seconds(10);

AccountFoldersController::AccountFoldersController(AccountState *state, AccountFoldersView *view, QObject *parent)
    : QObject{parent}
    , _accountState(state)
    , _view(view)
{
    if (!_view || !_accountState || !_accountState->account())
        return;

    _accountId = _accountState->account()->uuid();

    buildMenuActions();

    FolderModelController *modelController = new FolderModelController(_accountId, this);
    connect(modelController, &FolderModelController::currentFolderChanged, this, &AccountFoldersController::onFolderChanged);

    QStandardItemModel *model = modelController->itemModel();
    _view->setItemModels(model, modelController->selectionModel());

    connect(_view, &AccountFoldersView::addFolderTriggered, this, &AccountFoldersController::onAddFolder);
    connect(_view, &AccountFoldersView::virtualFilesSwitchTriggered, this, &AccountFoldersController::onVirtualFilesSwitch);

    FolderMan *folderMan = FolderMan::instance();
    modelController->connectSignals(folderMan);

    connect(folderMan, &FolderMan::unsyncedSpaceCountChanged, this, &AccountFoldersController::onUnsyncedSpaceCountChanged);
    updateVirtualFilesSwitch();

    connect(_view, &AccountFoldersView::openProviderSettingsTriggered, this, &AccountFoldersController::onOpenProviderSettingsFromNotice);
    // Folder::backendState() changes come with a sync state change
    connect(folderMan, &FolderMan::folderSyncStateChange, this, [this](Folder *folder) {
        if (!folder) {
            _availabilityCache.clear();
            updateProviderSettingsNotice();
        } else if (isAccountFolder(folder)) {
            // the backend scanned, went offline, ...: what is downloaded may have changed
            _availabilityCache.remove(folder->id());
            updateProviderSettingsNotice();
        }
    });
    // both come before the folders go, which still change their state while they go: once they are gone
    const auto updateLater = [this](const QUuid &accountId) {
        if (accountId.isNull() || accountId == _accountId) {
            QMetaObject::invokeMethod(this, &AccountFoldersController::updateProviderSettingsNotice, Qt::QueuedConnection);
        }
    };
    connect(folderMan, &FolderMan::folderRemoved, this, updateLater);
    connect(folderMan, &FolderMan::folderRemoved, this, [this](const QUuid &, Folder *folder) {
        if (folder) {
            _availabilityCache.remove(folder->id());
        }
    });
    connect(folderMan, &FolderMan::folderListChanged, this, updateLater);
    updateProviderSettingsNotice();

    connect(_view, &AccountFoldersView::showPreservedDataTriggered, this, &AccountFoldersController::onShowPreservedData);
    connect(_view, &AccountFoldersView::dismissPreservedDataTriggered, this, &AccountFoldersController::onDismissPreservedData);
    // any account: those of removed accounts are shown with every account
    connect(folderMan, &FolderMan::preservedUserDataChanged, this, &AccountFoldersController::updatePreservedDataNotices);
    connect(AccountManager::instance(), &AccountManager::accountRemoved, this, &AccountFoldersController::updatePreservedDataNotices);
    updatePreservedDataNotices();

    connect(folderMan, &FolderMan::evictionsFailed, this, &AccountFoldersController::onEvictionsFailed);
}

bool AccountFoldersController::isAccountFolder(Folder *folder) const
{
    return folder && folder->accountState() && folder->accountState()->account() && folder->accountState()->account()->uuid() == _accountId;
}

void AccountFoldersController::onUnsyncedSpaceCountChanged(const QUuid &accountId, int unsyncedSpaceCount, int totalSpaceCount)
{
    if (accountId != _accountId)
        return;

    // a File Provider account can't get folders while this build can't load the File Provider, see FolderWizard::Setup
    const bool fileProviderUnavailable = FolderMan::instance()->accountUsesFileProvider(_accountId)
        && VfsPluginManager::instance().preferredVfsModeForNewFolders() != Vfs::MacFileProvider;
    _view->enableAddFolder(unsyncedSpaceCount > 0 && !fileProviderUnavailable);
    // sometimes we have folders that are related to a space which has been removed server side. Because of this,
    // sometimes the total "synced" count can be larger than the space count, so min the diff to get something reasonable
    int reasonableCount = qMin(totalSpaceCount - unsyncedSpaceCount, totalSpaceCount);
    _view->setSyncedFolderCount(reasonableCount, totalSpaceCount);
    updateVirtualFilesSwitch();
}

void AccountFoldersController::updateVirtualFilesSwitch()
{
    FolderMan *folderMan = FolderMan::instance();
    switch (folderMan->virtualFilesSwitch(_accountId)) {
    case FolderMan::VirtualFilesSwitch::None:
        _view->setVirtualFilesSwitch({});
        break;
    case FolderMan::VirtualFilesSwitch::ToFileProvider:
        _view->setVirtualFilesSwitch(folderMan->isSwitchingToFileProvider(_accountId) ? tr("Cancel switching to virtual files")
                                                                                       : tr("Use virtual files for this account"));
        break;
    case FolderMan::VirtualFilesSwitch::ToClassic:
        _view->setVirtualFilesSwitch(tr("Stop using virtual files"));
        break;
    }
}

void AccountFoldersController::onVirtualFilesSwitch()
{
    if (!_accountState || !_accountState->account())
        return;

    FolderMan *folderMan = FolderMan::instance();
    const auto direction = folderMan->virtualFilesSwitch(_accountId);
    if (direction == FolderMan::VirtualFilesSwitch::ToFileProvider) {
        if (folderMan->isSwitchingToFileProvider(_accountId)) {
            qCInfo(lcAccountFoldersController) << "Cancelling the switch of account" << _accountId << "to virtual files";
            // the switch reports it through its callback
            folderMan->cancelSwitchToFileProvider(_accountId);
            return;
        }
        const QString blocker = folderMan->switchToFileProviderBlocker(_accountId);
        if (!blocker.isEmpty()) {
            QMessageBox msgBox(QMessageBox::Information, tr("Virtual files can't be used yet"), blocker, QMessageBox::Ok, ocApp()->mainWindow());
            msgBox.setObjectName("virtualFilesSwitchBlockedDialog");
            msgBox.exec();
            return;
        }

        QMessageBox msgBox(QMessageBox::Question, tr("Use virtual files for this account?"),
            tr("<p>The %1 of this account will be shown in Finder under Locations, and their files will be downloaded when you open them.</p>"
               "<p>First, every folder of the account is synchronized one last time. Then your current local folders are kept as they "
               "are, but they will no longer be synchronized. Hidden files, ignored files and conflict copies in them were never "
               "uploaded: they exist only there.</p>"
               "<p>If a folder can't be synchronized completely, or files change meanwhile, nothing is switched.</p>")
                .arg(CommonStrings::spaces()),
            QMessageBox::Yes | QMessageBox::No, ocApp()->mainWindow());
        msgBox.setObjectName("confirmUseVirtualFilesDialog");
        msgBox.button(QMessageBox::Yes)->setText(tr("Use virtual files"));
        msgBox.button(QMessageBox::Yes)->setObjectName("useVirtualFilesButton");
        msgBox.button(QMessageBox::No)->setText(tr("Cancel"));
        msgBox.button(QMessageBox::No)->setObjectName("cancelUseVirtualFilesButton");
        if (msgBox.exec() == QMessageBox::No)
            return;

        qCInfo(lcAccountFoldersController) << "Switching account" << _accountId << "to virtual files after a final sync";
        QPointer<AccountFoldersController> self(this);
        folderMan->switchAccountToFileProviderAfterFinalSync(_accountState, [self](const FolderMan::VirtualFilesSwitchResult &result) {
            if (self) {
                self->showVirtualFilesSwitchResult(FolderMan::VirtualFilesSwitch::ToFileProvider, result);
            }
        });
        updateVirtualFilesSwitch();
    } else if (direction == FolderMan::VirtualFilesSwitch::ToClassic) {
        const QString blocker = folderMan->switchToClassicBlocker(_accountId);
        if (!blocker.isEmpty()) {
            QMessageBox msgBox(QMessageBox::Information, tr("Virtual files can't be switched off"), blocker, QMessageBox::Ok, ocApp()->mainWindow());
            msgBox.setObjectName("virtualFilesSwitchBlockedDialog");
            msgBox.exec();
            return;
        }

        QMessageBox msgBox(QMessageBox::Question, tr("Stop using virtual files?"),
            tr("<p>Each %1 of this account that is shown in Finder will be synchronized to a folder on this computer again, and all its "
               "files will be downloaded. The other %2 stay unsynchronized.</p>"
               "<p>The files are removed from Finder's Locations. Changes that were not uploaded yet are preserved by macOS.</p>")
                .arg(CommonStrings::space(), CommonStrings::spaces()),
            QMessageBox::Yes | QMessageBox::No, ocApp()->mainWindow());
        msgBox.setObjectName("confirmStopUsingVirtualFilesDialog");
        msgBox.button(QMessageBox::Yes)->setText(tr("Stop using virtual files"));
        msgBox.button(QMessageBox::Yes)->setObjectName("stopUsingVirtualFilesButton");
        msgBox.button(QMessageBox::No)->setText(tr("Cancel"));
        msgBox.button(QMessageBox::No)->setObjectName("cancelStopUsingVirtualFilesButton");
        if (msgBox.exec() == QMessageBox::No)
            return;

        qCInfo(lcAccountFoldersController) << "Switching account" << _accountId << "from virtual files to synchronized folders";
        showVirtualFilesSwitchResult(FolderMan::VirtualFilesSwitch::ToClassic, folderMan->switchAccountToClassic(_accountState));
    }
}

void AccountFoldersController::showVirtualFilesSwitchResult(FolderMan::VirtualFilesSwitch direction, const FolderMan::VirtualFilesSwitchResult &result)
{
    updateVirtualFilesSwitch();
    updateProviderSettingsNotice();

    if (!result.error.isEmpty()) {
        QMessageBox msgBox(QMessageBox::Warning, tr("Virtual files"), result.error, QMessageBox::Ok, ocApp()->mainWindow());
        msgBox.setObjectName("virtualFilesSwitchFailedDialog");
        msgBox.exec();
        return;
    }

    QString message;
    if (direction == FolderMan::VirtualFilesSwitch::ToFileProvider) {
        message = tr("<p>The %1 of this account are now shown in Finder under Locations.</p>"
                     "<p>If they don't appear there, macOS may still have %2 switched off: switch it on once in System Settings, "
                     "General, Login Items &amp; Extensions, File Providers.</p>")
                      .arg(CommonStrings::spaces(), Theme::instance()->appNameGUI().toHtmlEscaped());
        if (!result.unsyncedLocalPaths.isEmpty()) {
            QString paths;
            for (const QString &path : std::as_const(result.unsyncedLocalPaths)) {
                paths += QStringLiteral("<li>%1</li>").arg(path.toHtmlEscaped());
            }
            message += tr("<p>These folders were synchronized one last time and are kept as they are, no longer synchronized. Hidden "
                          "files, ignored files and conflict copies in them were never uploaded and exist only there:</p><ul>%1</ul>")
                           .arg(paths);
        }
        if (result.localOnlyFileCount > 0) {
            QString files;
            for (const QString &path : std::as_const(result.localOnlyFiles)) {
                files += QStringLiteral("<li>%1</li>").arg(path.toHtmlEscaped());
            }
            const auto more = result.localOnlyFileCount - result.localOnlyFiles.size();
            if (more > 0) {
                files += QStringLiteral("<li>%1</li>").arg(tr("and %n more", nullptr, int(more)));
            }
            message += tr("<p>The final synchronization found these ignored files and conflict copies, which exist only there:</p><ul>%1</ul>")
                           .arg(files);
        }
    } else {
        // the system tells where once the account's domain is gone, which may take a while: see updatePreservedDataNotices()
        message = tr("<p>The %1 of this account are synchronized to folders in %2 again.</p>"
                     "<p>If macOS keeps changes that were not uploaded yet, this account's page shows the folder it keeps them in.</p>")
                      .arg(CommonStrings::spaces(), QDir::toNativeSeparators(_accountState ? _accountState->account()->defaultSyncRoot() : QString()).toHtmlEscaped());
    }
    if (!result.failedSpaces.isEmpty()) {
        QStringList names;
        for (const QString &name : std::as_const(result.failedSpaces)) {
            names.append(name.toHtmlEscaped());
        }
        //: %1 is 'folders' or 'Spaces', %2 the list of names, %3 is 'folder' or 'Space'
        message += tr("<p>These %1 could not be added: %2. You can add them with “Add new %3 sync…”.</p>")
                       .arg(CommonStrings::spaces(), names.join(QStringLiteral(", ")), CommonStrings::space());
    }
    QMessageBox msgBox(result.failedSpaces.isEmpty() ? QMessageBox::Information : QMessageBox::Warning, tr("Virtual files"), message, QMessageBox::Ok,
        ocApp()->mainWindow());
    msgBox.setObjectName("virtualFilesSwitchDoneDialog");
    msgBox.exec();
}

void AccountFoldersController::updateProviderSettingsNotice()
{
    _view->setProviderSettingsNotice(firstFolderDisabledByUser() != nullptr);
}

Folder *AccountFoldersController::firstFolderDisabledByUser() const
{
    for (Folder *f : FolderMan::instance()->foldersForAccount(_accountId)) {
        if (f->backendState() == Vfs::BackendState::DisabledByUser) {
            return f;
        }
    }
    return nullptr;
}

void AccountFoldersController::updatePreservedDataNotices()
{
    FolderMan *folderMan = FolderMan::instance();
    QList<AccountFoldersView::PreservedDataNotice> notices;
    const auto addNotices = [&](const QUuid &accountId, bool removedAccount) {
        for (const auto &entry : folderMan->preservedUserData(accountId)) {
            const QString when = QLocale().toString(entry.time.toLocalTime(), QLocale::ShortFormat);
            const QString where = QDir::toNativeSeparators(entry.path);
            //: %1 is a date and time, %2 the path of a folder
            const QString text = removedAccount
                ? tr("macOS kept changes that had not been uploaded yet when the virtual files of a removed account were removed on %1. "
                     "They are in %2")
                      .arg(when, where)
                : tr("macOS kept changes that had not been uploaded yet when virtual files of this account were removed on %1. They are in %2")
                      .arg(when, where);
            notices.append({accountId, entry.path, text, QFileInfo::exists(entry.path)});
        }
    };
    addNotices(_accountId, false);
    for (const QUuid &accountId : folderMan->accountsWithPreservedUserData()) {
        if (accountId != _accountId && !AccountManager::instance()->accountState(accountId)) {
            addNotices(accountId, true);
        }
    }
    _view->setPreservedDataNotices(notices);
}

void AccountFoldersController::onShowPreservedData(const QString &path)
{
    if (QFileInfo::exists(path)) {
        showInFileManager(path);
    }
}

void AccountFoldersController::onDismissPreservedData(const QUuid &accountId, const QString &path)
{
    // announced: every account's page updates
    FolderMan::instance()->dismissPreservedUserData(accountId, path);
}

void AccountFoldersController::onKeepDownloaded()
{
    if (!_currentFolder || _currentFolder->definition().virtualFilesMode() != Vfs::MacFileProvider) {
        return;
    }

    qCInfo(lcAccountFoldersController) << "Keeping the files of" << _currentFolder->displayName() << "downloaded";
    _availabilityCache.remove(_currentFolder->id());
    if (!_currentFolder->vfs().setPinState(QString(), PinState::AlwaysLocal)) {
        showMessage(QMessageBox::Warning, tr("Always keep downloaded"),
            tr("The files of “%1” can't be kept downloaded right now: they are not known yet, or the change could not be recorded. "
               "Try again once they are shown in Finder.")
                .arg(_currentFolder->displayName()),
            QStringLiteral("keepDownloadedFailedDialog"));
    }
}

void AccountFoldersController::onFreeUpSpace()
{
    if (!_currentFolder || _currentFolder->definition().virtualFilesMode() != Vfs::MacFileProvider) {
        return;
    }

    qCInfo(lcAccountFoldersController) << "Freeing up the space of" << _currentFolder->displayName();
    QPointer<Folder> folder = _currentFolder;
    _availabilityCache.remove(folder->id());
    _freeingUpSpace = folder;
    _evictionsFailedWhileFreeingUp = 0;
    const bool done = folder->vfs().setPinState(QString(), PinState::OnlineOnly);
    const int failedAtOnce = std::exchange(_evictionsFailedWhileFreeingUp, 0);
    _freeingUpSpace = nullptr;
    if (!folder) {
        return;
    }
    // one message: downloads that could not be removed also make the call fail
    if (failedAtOnce > 0) {
        showEvictionsFailed(folder, QString(), failedAtOnce);
    } else if (!done) {
        showMessage(QMessageBox::Warning, tr("Free up space"),
            tr("The downloaded files of “%1” can't be removed from this computer right now: they are not known yet, or the change "
               "could not be recorded. Try again once they are shown in Finder.")
                .arg(folder->displayName()),
            QStringLiteral("freeUpSpaceFailedDialog"));
    }
}

void AccountFoldersController::onEvictionsFailed(Folder *folder, const QString &relFilePath, int count)
{
    if (!isAccountFolder(folder) || count <= 0) {
        return;
    }
    _availabilityCache.remove(folder->id());
    if (folder == _freeingUpSpace) {
        _evictionsFailedWhileFreeingUp += count;
        return;
    }
    showEvictionsFailed(folder, relFilePath, count);
}

void AccountFoldersController::showEvictionsFailed(Folder *folder, const QString &relFilePath, int count)
{
    qCWarning(lcAccountFoldersController) << count << "downloaded files of" << folder->displayName() << relFilePath << "could not be removed";
    const QString name = relFilePath.isEmpty() ? folder->displayName() : QStringLiteral("%1/%2").arg(folder->displayName(), relFilePath);
    showMessage(QMessageBox::Warning, tr("Free up space"),
        tr("%n downloaded file(s) of “%1” could not be removed from this computer. They may be open in an application, or have changes "
           "that were not uploaded yet.",
            nullptr, count)
            .arg(name),
        QStringLiteral("evictionsFailedDialog"));
}

std::optional<VfsItemAvailability> AccountFoldersController::spaceAvailability(Folder *folder)
{
    auto it = _availabilityCache.find(folder->id());
    if (it != _availabilityCache.end() && it->age.isValid() && it->age.durationElapsed() < availabilityCacheTime) {
        return it->value;
    }
    CachedAvailability cached;
    if (const auto result = folder->vfs().availability(QString())) {
        cached.value = *result;
    }
    cached.age.start();
    _availabilityCache.insert(folder->id(), cached);
    return cached.value;
}

void AccountFoldersController::showMessage(QMessageBox::Icon icon, const QString &title, const QString &text, const QString &objectName)
{
    auto *msgBox = new QMessageBox(icon, title, text, QMessageBox::Ok, _view);
    msgBox->setObjectName(objectName);
    msgBox->setAttribute(Qt::WA_DeleteOnClose);
    msgBox->open();
}

void AccountFoldersController::onOpenProviderSettingsFromNotice()
{
    // one provider for all of the account's folders
    if (Folder *f = firstFolderDisabledByUser()) {
        qCInfo(lcAccountFoldersController) << "Opening the system settings of the provider of account" << _accountId;
        f->vfs().openProviderSettings();
    }
}

void AccountFoldersController::onFolderChanged(OCC::Folder *folder)
{
    if (_currentFolder == folder)
        return;

    _currentFolder = folder;
}

void AccountFoldersController::onAddFolder()
{
    emit requestAddFolder(_accountId);
}

void AccountFoldersController::buildMenuActions()
{
    QList<QAction *> itemActions;

    // only while the user has switched the File Provider off in the system settings, see updateActions()
    _openProviderSettings = new QAction(tr("Open System Settings"), this);
    _openProviderSettings->setObjectName("openProviderSettingsAction");
    _openProviderSettings->setVisible(false);
    itemActions.push_back(_openProviderSettings);
    connect(_openProviderSettings, &QAction::triggered, this, &AccountFoldersController::onOpenProviderSettings);

    // show in finder
    _showInSystemFolder = new QAction(CommonStrings::showInFileBrowser(), this);
    _showInSystemFolder->setObjectName("showInFileSystemAction");
    itemActions.push_back(_showInSystemFolder);
    connect(_showInSystemFolder, &QAction::triggered, this, &AccountFoldersController::onShowInSystemFolder);

    if (_accountState->account()->capabilities().privateLinkPropertyAvailable()) {
        _showInBrowser = new QAction(CommonStrings::showInWebBrowser(), this);
        _showInBrowser->setObjectName("showInBrowserAction");
        itemActions.push_back(_showInBrowser);
        connect(_showInBrowser, &QAction::triggered, this, &AccountFoldersController::onShowInBrowser);
    }

    QAction *separator = new QAction(this);
    // I don't think this is particularly useful but shouldn't hurt
    separator->setObjectName("sparatorAction");
    separator->setSeparator(true);
    itemActions.push_back(separator);

    _forceSync = new QAction(tr("Sync now"), this);
    _forceSync->setObjectName("forceSyncAction");
    itemActions.push_back(_forceSync);
    connect(_forceSync, &QAction::triggered, this, &AccountFoldersController::onForceSync);

    _pauseSync = new QAction(this);
    _pauseSync->setObjectName("pauseSyncAction");
    itemActions.push_back(_pauseSync);
    connect(_pauseSync, &QAction::triggered, this, &AccountFoldersController::onTogglePauseSync);

    _chooseSync = new QAction(tr("Manage subfolder sync"), this);
    _chooseSync->setObjectName("selectiveSyncAction");

    Vfs::Mode mode = VfsPluginManager::instance().bestAvailableVfsMode();
    if (mode == Vfs::WindowsCfApi) {
        // need extra checks:
        if (Theme::instance()->forceVirtualFilesOption()) {
            // get rid of choose sync action as it can never be enabled
            // yes this is a slightly strange way to do this but think of the alternative code...blech.
            delete _chooseSync;
            _chooseSync = nullptr;
        } else {
            _enableVfs = new QAction(this);
            _enableVfs->setObjectName("enableVfsAction");
            itemActions.push_back(_enableVfs);
            connect(_enableVfs, &QAction::triggered, this, &AccountFoldersController::onEnableVfs);
        }
    }

    // File Provider folders only, see updateActions()
    _pinSeparator = new QAction(this);
    _pinSeparator->setSeparator(true);
    _pinSeparator->setVisible(false);
    itemActions.push_back(_pinSeparator);

    // what the Space's root has downloaded, for information
    _availability = new QAction(this);
    _availability->setObjectName("availabilityAction");
    _availability->setEnabled(false);
    _availability->setVisible(false);
    itemActions.push_back(_availability);

    _keepDownloaded = new QAction(tr("Always keep downloaded"), this);
    _keepDownloaded->setObjectName("alwaysKeepDownloadedAction");
    _keepDownloaded->setVisible(false);
    itemActions.push_back(_keepDownloaded);
    connect(_keepDownloaded, &QAction::triggered, this, &AccountFoldersController::onKeepDownloaded);

    _freeUpSpace = new QAction(tr("Free up space"), this);
    _freeUpSpace->setObjectName("freeUpSpaceAction");
    _freeUpSpace->setVisible(false);
    itemActions.push_back(_freeUpSpace);
    connect(_freeUpSpace, &QAction::triggered, this, &AccountFoldersController::onFreeUpSpace);

    if (_chooseSync) {
        itemActions.push_back(_chooseSync);
        connect(_chooseSync, &QAction::triggered, this, &AccountFoldersController::onChooseSync);
    }

    //: This shows as 'Remove folder sync' or 'Remove Space sync'
    QString removeSyncString = tr("Remove %1 sync").arg(CommonStrings::space());
    _removeSync = new QAction(removeSyncString, this);
    _removeSync->setObjectName("removeFolderSyncAction");
    itemActions.push_back(_removeSync);
    connect(_removeSync, &QAction::triggered, this, &AccountFoldersController::onRemoveSync);

    connect(_view, &AccountFoldersView::requestActionsUpdate, this, &AccountFoldersController::updateActions);
    _view->setFolderActions(itemActions);
}


void AccountFoldersController::onEnableVfs()
{
    if (!_currentFolder || VfsPluginManager::instance().bestAvailableVfsMode() != Vfs::WindowsCfApi)
        return;

    if (!_currentFolder->virtualFilesEnabled()) {
        qCInfo(lcAccountFoldersController) << "Enabling vfs support for folder" << _currentFolder->path();

        // Change the folder vfs mode and load the plugin
        _currentFolder->setVirtualFilesEnabled(true);
    } else {
        QMessageBox msgBox(QMessageBox::Question, tr("Disable virtual file support?"),
            tr("This action will disable virtual file support. As a consequence contents of folders that "
               "are currently marked as 'available online only' will be downloaded."
               "\n\n"
               "The only advantage of disabling virtual file support is that the selective sync feature "
               "will become available again."
               "\n\n"
               "This action will abort any currently running synchronization."),
            QMessageBox::Yes | QMessageBox::No, ocApp()->mainWindow());
        msgBox.setObjectName("confirmDisableVfsDialog");
        msgBox.button(QMessageBox::Yes)->setText(tr("Disable support"));
        msgBox.button(QMessageBox::Yes)->setObjectName("disableVfsButton");
        msgBox.button(QMessageBox::No)->setText(tr("Cancel"));
        msgBox.button(QMessageBox::No)->setObjectName("cancelDisableVfsButton");

        int result = msgBox.exec();
        if (result == QDialog::Rejected)
            return;

        qCInfo(lcAccountFoldersController) << "Disabling vfs support for folder" << _currentFolder->path();

        // Also wipes virtual files, schedules remote discovery
        _currentFolder->setVirtualFilesEnabled(false);
    }
}


void AccountFoldersController::updateActions()
{
    // the checks for _currentFolder are twofold:
    // obvs we don't want to try to access values that aren't there
    // furthermore, we do need to disable if the current folder selection
    // is empty so it's actually a key part of the evaluation for action state here
    // so doing a general if(!_curentFolder) return; handling is not correct
    // a File Provider folder has no subfolder sync, and can't be switched to another vfs mode in place
    const bool isFileProviderFolder = _currentFolder && _currentFolder->definition().virtualFilesMode() == Vfs::MacFileProvider;
    // the user visible path of a File Provider folder is empty until its vfs has started. Never look at it on disk here: it is in the
    // File Provider domain, and a name the system hasn't listed yet makes it ask the extension, which asks this app on this thread.
    // A classic folder's path is an ordinary folder
    const QString userVisiblePath = _currentFolder ? _currentFolder->userVisiblePath() : QString();
    _showInSystemFolder->setEnabled(!userVisiblePath.isEmpty() && (isFileProviderFolder || QFileInfo::exists(userVisiblePath)));

    const bool disabledByUser = isFileProviderFolder && _currentFolder->backendState() == Vfs::BackendState::DisabledByUser;
    _openProviderSettings->setVisible(disabledByUser);
    _openProviderSettings->setEnabled(disabledByUser);

    if (_showInBrowser)
        _showInBrowser->setEnabled(_currentFolder && _currentFolder->isConnected() && _currentFolder->isAvailable());

    _forceSync->setEnabled(_currentFolder && _currentFolder->canSync());
    _forceSync->setText(_currentFolder && _currentFolder->isSyncRunning() ? tr("Restart sync") : tr("Sync now"));

    _pauseSync->setText(_currentFolder && _currentFolder->syncPaused() ? tr("Resume sync") : tr("Pause sync"));
    // this is a bit nuanced: we want to enable pause if the folder is disconnected as this is always a safe operation. if it *is* connected
    // we only want to enabled the action if the folder is available. If the folder is not available pause makes no sense as there is nothing to sync to
    // as the space is missing, server side.
    _pauseSync->setEnabled(_currentFolder && (!_currentFolder->isConnected() || _currentFolder->isAvailable()));

    _removeSync->setEnabled(_currentFolder);

    if (_enableVfs) {
        _enableVfs->setVisible(!isFileProviderFolder);
        _enableVfs->setText(_currentFolder && _currentFolder->virtualFilesEnabled() ? tr("Deactivate virtual files") : tr("Activate virtual files"));
        if (isFileProviderFolder) {
            _enableVfs->setEnabled(false);
        } else {
            // we can't block existence of the action when the folder path doesn't support vfs, so disable it here just in case
            // todo: DC-219 hopefully this check can go away
            QString pathError = Vfs::pathSupportDetail(_currentFolder->path(), Vfs::WindowsCfApi);
            _enableVfs->setEnabled(pathError.isEmpty() && _currentFolder->canSync());
        }
    }

    // the Space's downloads: unknown while it isn't shown in Finder yet, then both are offered and the attempt says why it fails
    std::optional<VfsItemAvailability> availability;
    bool keptDownloaded = false;
    if (isFileProviderFolder) {
        availability = spaceAvailability(_currentFolder);
        const auto pin = _currentFolder->vfs().pinState(QString());
        keptDownloaded = pin && *pin == PinState::AlwaysLocal;
    }
    _pinSeparator->setVisible(isFileProviderFolder);
    _availability->setVisible(availability.has_value());
    _availability->setText(availability ? Utility::enumToDisplayName(*availability) : QString());
    _keepDownloaded->setVisible(isFileProviderFolder);
    _keepDownloaded->setEnabled(isFileProviderFolder && !keptDownloaded);
    _freeUpSpace->setVisible(isFileProviderFolder);
    _freeUpSpace->setEnabled(isFileProviderFolder
        && (keptDownloaded || !availability || (*availability != VfsItemAvailability::AllDehydrated && *availability != VfsItemAvailability::OnlineOnly)));

    if (_chooseSync) {
        _chooseSync->setVisible(!isFileProviderFolder);
        _chooseSync->setEnabled(_currentFolder && _currentFolder->isConnected() && _currentFolder->isAvailable() && !_currentFolder->virtualFilesEnabled());
    }
}

void AccountFoldersController::onOpenProviderSettings()
{
    if (!_currentFolder)
        return;

    qCInfo(lcAccountFoldersController) << "Opening the system settings of the provider of folder" << _currentFolder->displayName();
    _currentFolder->vfs().openProviderSettings();
}

void OCC::AccountFoldersController::onShowInSystemFolder()
{
    if (!_currentFolder)
        return;

    // a File Provider folder's path is not looked at on disk (see updateActions()): the file manager runs in a process of its own
    const bool isFileProviderFolder = _currentFolder->definition().virtualFilesMode() == Vfs::MacFileProvider;
    const QString userVisiblePath = _currentFolder->userVisiblePath();
    if (!userVisiblePath.isEmpty() && (isFileProviderFolder || QFileInfo::exists(userVisiblePath)))
        showInFileManager(userVisiblePath);
}

void AccountFoldersController::onShowInBrowser()
{
    if (!_currentFolder)
        return;

    QString path = _currentFolder->remotePathTrailingSlash();
    QUrl davUrl = _currentFolder->webDavUrl();
    fetchPrivateLinkUrl(_accountState->account(), davUrl, path, this, [](const QUrl &url) { Utility::openBrowser(url, nullptr); });
}

void AccountFoldersController::onForceSync()
{
    if (!_currentFolder)
        return;

    if (NetworkInformation::instance()->isMetered() && ConfigFile().pauseSyncWhenMetered()) {
        QMessageBox messageBox(QMessageBox::Question, tr("Internet connection is metered"),
            tr("Synchronization is paused because the Internet connection is a metered connection"
               "<p>Do you really want to force a Synchronization now?"),
            QMessageBox::Yes | QMessageBox::No, ocApp()->mainWindow());
        messageBox.setObjectName("confirmForceSyncWhenMeteredDialog");
        messageBox.button(QMessageBox::No)->setObjectName("cancelForceSyncWhenMeteredButton");
        messageBox.button(QMessageBox::Yes)->setObjectName("forceSyncWhenMeteredButton");
        int result = messageBox.exec();
        if (result == QMessageBox::No)
            return;
    }

    FolderMan::instance()->forceFolderSync(_currentFolder);
}

void AccountFoldersController::onTogglePauseSync()
{
    if (!_currentFolder)
        return;

    bool currentlyPaused = _currentFolder->syncPaused();

    if (!currentlyPaused) {
        if (_currentFolder->isSyncRunning()) {
            QMessageBox msgbox(QMessageBox::Question, tr("Sync Running"), tr("The sync operation is running.<br/>Do you want to stop it?"),
                QMessageBox::Yes | QMessageBox::No, ocApp()->mainWindow());
            msgbox.setDefaultButton(QMessageBox::No);
            msgbox.setObjectName("confirmPauseRunningSyncDialog");
            msgbox.button(QMessageBox::Yes)->setObjectName("pauseRunningSyncButton");
            msgbox.button(QMessageBox::No)->setObjectName("cancelPausRunningSyncButton");
            int result = msgbox.exec();
            if (result == QMessageBox::No)
                return;
            _currentFolder->slotTerminateSync(tr("Sync paused by user"));
        }
    }

    // todo: what is this really for? if we are pausing do we actually need it or only on resume?
    // if we do need it, it should probably move to the setSyncPaused function so it never gets missed
    _currentFolder->nextSyncForceFullLocalDiscovery(); // ensure we don't forget about local errors
    _currentFolder->setSyncPaused(!currentlyPaused);
}

void AccountFoldersController::onRemoveSync()
{
    if (!_currentFolder)
        return;

    qCInfo(lcAccountFoldersController) << "Remove Folder " << _currentFolder->path();
    QString shortGuiLocalPath = _currentFolder->shortGuiLocalPath();

    QMessageBox msgBox(QMessageBox::Question, tr("Confirm Folder Sync Connection Removal"),
        tr("<p>Do you really want to stop syncing the folder <i>%1</i>?</p>"
           "<p><b>Note:</b> This will <b>not</b> delete any files.</p>")
            .arg(shortGuiLocalPath),
        QMessageBox::Yes | QMessageBox::No, ocApp()->mainWindow());
    msgBox.button(QMessageBox::Yes)->setText(tr("Remove Folder Sync Connection"));
    msgBox.button(QMessageBox::No)->setText(tr("Cancel"));
    msgBox.setObjectName("confirmRemoveFolderSyncDialog");
    msgBox.button(QMessageBox::Yes)->setObjectName("removeFolderSyncButton");
    msgBox.button(QMessageBox::No)->setObjectName("cancelRemoveFolderSyncButton");

    int result = msgBox.exec();
    if (result == QMessageBox::No)
        return;
    // todo: make it a signal
    FolderMan::instance()->removeFolderFromGui(_currentFolder);
}

void AccountFoldersController::onChooseSync()
{
    if (!_currentFolder || !_accountState || !_accountState->account()) {
        return;
    }

    bool ok;
    QSet<QString> selectiveSyncList = _currentFolder->selectiveSyncExclusions();
    if (selectiveSyncList.isEmpty())
        return;

    // this widget gets reparented to the layout in the AccountModalWidget so should be cleaned up there
    auto *selectiveSync = new SelectiveSyncWidget(_accountState->account(), nullptr);
    selectiveSync->setDavUrl(_currentFolder->webDavUrl());
    selectiveSync->setFolderInfo(_currentFolder->remotePath(), _currentFolder->displayName(), selectiveSyncList);

    // the account modal widget is auto-deleted by the handler, currently the AccountView, when it emits "finished"
    // as with so many of these async impls the details are way too complicated but that's a topic for a future refactoring
    auto *modalWidget = new AccountModalWidget(tr("Choose what to sync"), selectiveSync, nullptr);
    modalWidget->setStandardButtons(QDialogButtonBox::Cancel | QDialogButtonBox::Ok);
    connect(modalWidget, &AccountModalWidget::accepted, this, [selectiveSync, this] {
        if (!_currentFolder)
            return;
        _currentFolder->updateSelectiveSyncExclusions(selectiveSync->createBlackList());
        FolderMan::instance()->forceFolderSync(_currentFolder);
    });

    emit requestAccountModalWidget(modalWidget);
}
}
