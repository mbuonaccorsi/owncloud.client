/*
 * Copyright (C) by Klaas Freitag <freitag@owncloud.com>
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

#include "folderman.h"

#include "accessmanager.h"
#include "account.h"
#include "accountmanager.h"
#include "accountstate.h"
#include "common/asserts.h"
#include "commonstrings.h"
#include "configfile.h"
#include "folder.h"
#include "foldermanagement/folderbuilder.h"
#include "foldermanagement/foldermanagementutils.h"
#include "gui/networkinformation.h"
#include "guiutility.h"
#include "libsync/syncengine.h"
#include "lockwatcher.h"
#include "progressdispatcher.h"
#include "scheduling/syncscheduler.h"
#include "socketapi/socketapi.h"
#include "spacesmanager.h"
#include "syncresult.h"
#include "theme.h"


#ifdef Q_OS_WIN
#include "common/utility_win.h"
#endif

#include <QMessageBox>
#include <QMutableSetIterator>
#include <QNetworkProxy>
#include <QPointer>
#include <QStringLiteral>
#include <QTimer>

using namespace std::chrono;
using namespace std::chrono_literals;

namespace {
// the vfs mode of every folder of an account, see FolderMan::accountUsesFileProvider()
QString accountVirtualFilesModeC()
{
    return QStringLiteral("virtualFilesMode");
}
}

namespace OCC {


Q_LOGGING_CATEGORY(lcFolderMan, "gui.folder.manager", QtInfoMsg)

void TrayOverallStatusResult::addResult(Folder *f)
{
    _overallStatus._numNewConflictItems += f->syncResult()._numNewConflictItems;
    _overallStatus._numErrorItems += f->syncResult()._numErrorItems;
    _overallStatus._numBlacklistErrors += f->syncResult()._numBlacklistErrors;

    auto time = f->lastSyncTime();
    if (time > lastSyncDone) {
        lastSyncDone = time;
    }

    // use status of the folder
    auto status = f->syncPaused() || NetworkInformation::instance()->isBehindCaptivePortal() || NetworkInformation::instance()->isMetered()
        ? SyncResult::Paused
        : f->syncResult().status();
    // in case the linked account is not connected -> we are offline
    if (!f->isConnected()) {
        status = SyncResult::Offline;
    }
    // undefined state means we are in trouble
    if (status == SyncResult::Undefined) {
        status = SyncResult::Problem;
    }
    if (status > _overallStatus.status()) {
        _overallStatus.setStatus(status);
    }
}

const SyncResult &TrayOverallStatusResult::overallStatus() const
{
    return _overallStatus;
}

FolderMan *FolderMan::_instance = nullptr;

FolderMan::FolderMan()
    : _lockWatcher(new LockWatcher)
    , _scheduler(new SyncScheduler(this))
    , _socketApi(new SocketApi)
{
    auto settings = ConfigFile::makeQSettings();
    if (settings.contains(IgnoreHiddenFilesKey)) {
        _ignoreHiddenFiles = settings.value(IgnoreHiddenFilesKey).toBool();
    } else {
        settings.setValue(IgnoreHiddenFilesKey, _ignoreHiddenFiles); // defaults to true
    }

    if (settings.contains(MoveToTrashKey)) {
        _moveToTrash = settings.value(MoveToTrashKey).toBool();
    } else {
        _moveToTrash = Theme::instance()->moveToTrashDefaultValue();
        settings.setValue(MoveToTrashKey, _moveToTrash);
    }

    connect(AccountManager::instance(), &AccountManager::accountRemoved, this, &FolderMan::slotRemoveFoldersForAccount);
    // a removal of File Provider data ends asynchronously, often after the folders that asked for it are gone
    connect(FileProviderPreservedData::notifier(), &FileProviderPreservedDataNotifier::changed, this, &FolderMan::preservedUserDataChanged);

    connect(_lockWatcher.data(), &LockWatcher::fileUnlocked, this, [this](const QString &path, FileSystem::LockMode) {
        if (Folder *f = folderForPath(path)) {
            // Treat this equivalently to the file being reported by the file watcher
            f->slotWatchedPathsChanged({path}, Folder::ChangeReason::UnLock);
        }
    });
}

FolderMan *FolderMan::instance()
{
    Q_ASSERT(_instance);
    return _instance;
}

FolderMan::~FolderMan()
{
    // note we used to call shutdown here, but imo this is risky because it does quite a lot, and actually happens
    // "too late" for it to be effective anyway. Instead we must ensure shutdown is called by the app when quit is
    // underway.
    // hopefully pointless reality check that shutdown was called before destruction:
    Q_ASSERT(_folders.isEmpty());

    _instance = nullptr;
}

QList<Folder *> FolderMan::folders() const
{
    QList<Folder *> allFolders;
    QList accountIds = _folders.keys();
    for (QUuid id : std::as_const(accountIds))
        allFolders.append(_folders[id].values());

    return allFolders;
}

QList<Folder *> FolderMan::foldersForAccount(const QUuid &accountId)
{
    if (_folders.contains(accountId))
        return _folders[accountId].values();
    return {};
}

void FolderMan::shutdown()
{
    if (_folders.isEmpty())
        return;

    // ensure no new syncs are started from this point on
    setSyncEnabled(false);

    // notify interested parties *before* the folders are actually deleted - this is important in eg etagwatcher and the activity
    // tabs because they need the original folder pointers to update themselves. todo: review the use of the folder pointers in these
    // classes
    emit folderListChanged(QUuid(), {});

    // save all folder definitions using a single settings instance to avoid file write/read churn
    // the settings will be synced to file when the instance goes out of scope, at the latest
    QSettings settings = ConfigFile::makeQSettings();
    settings.beginGroup("Accounts");
    // clear the list of existing folders.
    QList<QUuid> accountIds = _folders.keys();
    for (auto id : std::as_const(accountIds)) {
        for (Folder *folder : std::as_const(_folders[id])) {
            // kill any running sync and wait for abort to finish
            if (folder->isSyncRunning()) {
                folder->slotTerminateSync(tr("Application shutting down"));
                QEventLoop waitLoop;
                QObject::connect(folder, &Folder::syncFinished, &waitLoop, &QEventLoop::quit);
                waitLoop.exec();
            }
            saveFolder(folder, settings);
            _socketApi->slotUnregisterPath(folder);
            folder->deleteLater();
        }
        _folders[id].clear();
        emit unsyncedSpaceCountChanged(id, 0, 0);
    }
    _folders.clear();
    _unsyncedSpaces.clear();
    _keptFileProviderSpaces.clear();
    // their folders are gone: no switch, and no callback either
    _pendingFileProviderSwitches.clear();
    Q_ASSERT(_folders.isEmpty());
}

void FolderMan::registerFolderWithSocketApi(Folder *folder)
{
    if (!folder)
        return;
    if (!QDir(folder->path()).exists())
        return;

    // register the folder with the socket API
    if (folder->canSync())
        _socketApi->slotRegisterPath(folder);
}

std::optional<qsizetype> FolderMan::setupFoldersFromConfig()
{
    setSyncEnabled(false);

    Q_ASSERT(_folders.isEmpty());

    auto settings = ConfigFile::makeQSettings();
    settings.beginGroup("Accounts");

    const auto &accountsWithSettings = settings.childGroups();
    qCInfo(lcFolderMan) << "Setup folders from settings file";

    for (const auto &account : AccountManager::instance()->accounts()) {
        const auto accountIndex = account->account()->groupIndex();
        Q_ASSERT(!accountIndex.isEmpty());
        if (!accountsWithSettings.contains(accountIndex)) {
            qCWarning(lcFolderMan) << "Account id from account manager is missing from Config";
            continue;
        }

        // Process config for this account.
        if (!addFoldersFromConfigByAccount(settings, account)) {
            return {};
        }
    }
    settings.endGroup(); // "Accounts"

    resumeInterruptedFileProviderRemovals();

    if (!_folders.empty()) {
        // couldn't this be "schedule new folders"?
        scheduleAllFolders();
        setSyncEnabled(true);
    }

    return _folders.size();
}

bool FolderMan::addFoldersFromConfigByAccount(QSettings &settings, AccountState *account)
{
    if (!account || !account->account() || !account->account()->spacesManager())
        return false;

    QList<QByteArray> deadFolders;

    QString accountGroup = account->account()->groupIndex();
    settings.beginGroup(QStringLiteral("%1/Folders").arg(accountGroup));

    const auto &childGroups = settings.childGroups();
    for (const auto &folderAlias : childGroups) {
        settings.beginGroup(folderAlias);

        FolderDefinition folderDefinition = FolderDefinition::load(settings, folderAlias.toUtf8());
        // this should NEVER happen
        Q_ASSERT(!folderDefinition.id().isEmpty());

        // this can only happen when loading from config
        // does not belong in general addFolder routine
        if (SyncJournalDb::dbIsTooNewForClient(folderDefinition.absoluteJournalPath())) {
            return false;
        }

        const bool isFileProviderFolder = folderDefinition.virtualFilesMode() == Vfs::MacFileProvider;
        if (isFileProviderFolder) {
            // the local path is a private stub that may have been cleaned away: re-create it (only the folder's exact stub)
            if (FolderManagementUtils::isFileProviderStubPath(folderDefinition.localPath(), account->account()->uuid(), folderDefinition.id())
                && FolderManagementUtils::prepareFolder(folderDefinition.localPath())) {
                // canonicalise again, now that the directory exists
                folderDefinition.setLocalPath(folderDefinition.localPath());
            }
        }

        Folder *folder = addFolder(account, folderDefinition);
        if (!folder && isFileProviderFolder) {
            // The user's files live in the File Provider domain, not in the local path, so a failure here (eg the plugin is
            // missing from this build) doesn't mean the folder is dead: keep its settings for the next launch.
            qCWarning(lcFolderMan) << "Unable to rebuild File Provider folder associated with space display name:" << folderDefinition.displayName()
                                   << ". The folder definition is kept in the configuration.";
            // its space must not get a second folder meanwhile, see hasKeptFileProviderDefinition()
            _keptFileProviderSpaces[account->account()->uuid()].insert(folderDefinition.spaceId());
            settings.endGroup(); // folder alias
            continue;
        }
        if (!folder) {
            // basically something went wrong when trying to recreate the Folder. Most egregious situation is the user deleted the
            // local folder manually instead of removing it via the gui, so it's still in the config, but can't possibly work.
            // Strange behavior results if the space is added back again using the same (original) local folder path, so we should
            // remove it from the config since it's dead anyway.
            qCWarning(lcFolderMan) << "Unable to rebuild previous folder associated with space display name:" << folderDefinition.displayName()
                                   << ". The associated folder definition will be removed from the configuration.";
            deadFolders.append(folderDefinition.id());
            settings.endGroup(); // folder alias
            continue;
        }

        // this is checked before the spaces manager has loaded the spaces so it will always be null.
        // this is a bit odd for now as in the gui it shows the unavailable state until after login. I think
        // in most cases this will be ok as it's not a common workflow, we just have it on demo
        // if we don't set this here a sync will be attempted, then it just shows as failed.
        folder->setAvailable(folder->space() != nullptr);

        settings.endGroup(); // folderAlias
    }
    settings.endGroup(); // accountId\Folders

    if (!deadFolders.isEmpty()) {
        settings.beginGroup(accountGroup);
        for (const auto &folderId : deadFolders) {
            removeFolderSettings(folderId, settings);
        }
        settings.endGroup();
    }

    GraphApi::SpacesManager *spaceMan = account->account()->spacesManager();
    _scheduler->connectSpacesManager(spaceMan);
    connect(spaceMan, &GraphApi::SpacesManager::spacesAdded, this, &FolderMan::onSpacesAdded);
    connect(spaceMan, &GraphApi::SpacesManager::spacesRemoved, this, &FolderMan::onSpacesRemoved);

    QUuid accountId = account->account()->uuid();
    emit folderListChanged(accountId, _folders[accountId].values());
    // at this stage the spaces manager tends to be empty
    int spaceCount = spaceMan->spacesCount();
    int unsyncedCount = _unsyncedSpaces.contains(accountId) ? _unsyncedSpaces[accountId].count() : 0;
    emit unsyncedSpaceCountChanged(accountId, unsyncedCount, spaceCount);

    return true;
}

void FolderMan::setUpInitialSyncFolders(AccountState *accountState, bool useVfs)
{
    if (accountState && accountState->account() && accountState->account()->spacesManager()) {
        GraphApi::SpacesManager *spaceMan = accountState->account()->spacesManager();

        // this replaces the old use of SpacesManager::checkReady which was overcomplicated.
        // short explanation: the spaces manager has to wait for the account credentials to be valid before it can load its spaces
        // folderman can't "force" that condiiton so it just has to wait for that setup to complete
        // normally the spaces manager should always be ready at this point, but if for whatever reason it's not, catch it when it is
        if (!spaceMan->isReady())
            connect(spaceMan, &GraphApi::SpacesManager::ready, this, [this, accountState, useVfs] { loadSpacesAndCreateFolders(accountState, useVfs); });
        else
            loadSpacesAndCreateFolders(accountState, useVfs);
    }
}

void FolderMan::loadSpacesAndCreateFolders(AccountState *accountState, bool useVfs, const std::optional<QSet<QString>> &onlySpaceIds)
{
    if (!accountState || !accountState->account())
        return;

    GraphApi::SpacesManager *spacesMgr = accountState->account()->spacesManager();
    if (!spacesMgr)
        return;

    auto spaces = spacesMgr->spaces();

    if (!spaces.isEmpty()) {
        setSyncEnabled(false);

        QSettings settings = ConfigFile::makeQSettings();
        settings.beginGroup("Accounts");

        // File Provider folders get their local (stub) path in addFolderFromScratch and have no sync root
        const QUuid accountId = accountState->account()->uuid();
        const bool fileProviderAvailable = VfsPluginManager::instance().preferredVfsModeForNewFolders() == Vfs::MacFileProvider;
        const bool useFileProvider = (useVfs && fileProviderAvailable) || accountUsesFileProvider(accountId);
        if (useFileProvider) {
            setAccountUsesFileProvider(accountState, true);
        }

        // prepare the root - reality check this as I think the user can change this from default? Yes they can but not for auto-loaded
        // folders eg on account creation, which is what is happening here.
        const QString localDir(accountState->account()->defaultSyncRoot());
        if (!useFileProvider) {
            if (!FolderManagementUtils::prepareFolder(localDir)) {
                return;
            }

            Utility::setupFavLink(localDir);
        }

        for (auto *space : std::as_const(spaces)) {
            if (onlySpaceIds && !onlySpaceIds->contains(space->id())) {
                continue;
            }
            if (hasKeptFileProviderDefinition(accountId, space->id())) {
                qCInfo(lcFolderMan) << "Not adding a folder for space" << space->displayName() << ": it has a File Provider folder that could not be loaded";
                continue;
            }
            if (useFileProvider && !fileProviderAvailable) {
                qCWarning(lcFolderMan) << "Not adding a folder for space" << space->displayName()
                                       << ": the account uses the File Provider, which is not available";
                continue;
            }
            FolderDefinition folderDef(space->webDavUrl(), space->id(), space->displayName());

            folderDef.setPriority(space->sortPriority());

            if (!useFileProvider) {
                QString localPath = findGoodPathForNewSyncFolder(localDir, folderDef.displayName(), NewFolderType::SpacesFolder, space->accountId());
                folderDef.setLocalPath(localPath);
            }
            folderDef.setTargetPath({});

            Folder *folder = addFolderFromScratch(accountState, std::move(folderDef), useVfs || useFileProvider);
            if (folder) {
                saveFolder(folder, settings);
                // oof - todo #50
                _scheduler->enqueueFolder(folder, SyncScheduler::Priority::High);
            }
        }
        setSyncEnabled(true);
        _scheduler->connectSpacesManager(spacesMgr);
        // initial load is complete, now we just wait for spaces to be added or removed incrementally
        // (unique: a virtual files switch runs this again for an account that is already connected)
        connect(spacesMgr, &GraphApi::SpacesManager::spacesAdded, this, &FolderMan::onSpacesAdded, Qt::UniqueConnection);
        connect(spacesMgr, &GraphApi::SpacesManager::spacesRemoved, this, &FolderMan::onSpacesRemoved, Qt::UniqueConnection);

        QUuid id = accountState->account()->uuid();
        emit folderListChanged(id, _folders[id].values());
        int spaceCount = spacesMgr->spacesCount();
        emit unsyncedSpaceCountChanged(id, _unsyncedSpaces[id].count(), spaceCount);
    }
}

void FolderMan::setUpInitialSpaces(AccountState *accountState)
{
    if (accountState && accountState->account() && accountState->account()->spacesManager()) {
        GraphApi::SpacesManager *spaceMan = accountState->account()->spacesManager();

        // this replaces the old use of SpacesManager::checkReady which was overcomplicated.
        // short explanation: the spaces manager has to wait for the account credentials to be valid before it can load its spaces
        // folderman can't "force" that condiiton so it just has to wait for that setup to complete
        // normally the spaces manager should always be ready at this point, but if for whatever reason it's not, catch it when it is
        if (!spaceMan->isReady())
            connect(spaceMan, &GraphApi::SpacesManager::ready, this, [this, accountState] { loadSpacesAlone(accountState); });
        else
            loadSpacesAlone(accountState);
    }
}

void FolderMan::loadSpacesAlone(AccountState *accountState)
{
    if (!accountState || !accountState->account())
        return;

    GraphApi::SpacesManager *spacesMgr = accountState->account()->spacesManager();
    if (!spacesMgr)
        return;

    auto spaces = spacesMgr->spaces();

    _scheduler->connectSpacesManager(spacesMgr);

    QUuid id = accountState->account()->uuid();
    int spaceCount = spacesMgr->spacesCount();
    onSpacesAdded(id, spaces, spaceCount);

    // initial load is complete, now we just wait for spaces to be added or removed incrementally
    connect(spacesMgr, &GraphApi::SpacesManager::spacesAdded, this, &FolderMan::onSpacesAdded);
    connect(spacesMgr, &GraphApi::SpacesManager::spacesRemoved, this, &FolderMan::onSpacesRemoved);
}


void FolderMan::onSpacesAdded(const QUuid &accountId, QList<GraphApi::Space *> spaces, int totalSpaceCount)
{
    // not a fan but the spaces manager doesn't have the account state, just the account. At the point that we correct the relationship
    // so that account "owns" account state, the spacesManager can include the account pointer in the signal to eliminate
    // this "need" for the singleton
    AccountState *accountState = AccountManager::instance()->accountState(accountId);
    if (!accountState || !accountState->account())
        return;

    QSet<GraphApi::Space *> newUnsyncedSpaces(spaces.cbegin(), spaces.cend());

    if (!_unsyncedSpaces.contains(accountId)) {
        _unsyncedSpaces.insert(accountId, {});
    }

    for (auto space : std::as_const(spaces)) {
        // be sure to eliminate any spaces that are already in the unsynced list to prevent auto-adding spaces that the
        // user explicitly removed from sync
        if (_unsyncedSpaces.contains(accountId) && _unsyncedSpaces[accountId].contains(space->id()))
            newUnsyncedSpaces.remove(space);
        else if (_folders.contains(accountId) && _folders[accountId].contains(space->id())) {
            newUnsyncedSpaces.remove(space);
            _folders[accountId][space->id()]->setAvailable(true);
        } else if (hasKeptFileProviderDefinition(accountId, space->id())) {
            // neither offered nor added: the space already has a folder, it just couldn't be loaded
            newUnsyncedSpaces.remove(space);
        }
    }

    if (newUnsyncedSpaces.isEmpty()) {
        // this normally happens when the folderman has loaded folders from config - the folders are created
        // before the spaces manager is ready so space count at that stage is zero, we catch the change here instead
        emit unsyncedSpaceCountChanged(accountId, _unsyncedSpaces[accountId].count(), totalSpaceCount);
        return;
    }

    if (Theme::instance()->syncNewlyDiscoveredSpaces()) {
        // Refactoring todo: why was this scheduled for "later" on the main event loop? aren't we already there?
        // where does this slot run if not on the main thread?
        // what needs to be processed "before" this loading routine that requires scheduling it for later?
        // if anything we should consider running the loading routines in a worker thread to avoid *blocking* the main
        // event loop.
        //  QTimer::singleShot(0, this, [this, account, unsycnedSpaces]() {
        // an account whose folders use the File Provider gets File Provider folders for its new spaces, too
        const bool useFileProvider = accountUsesFileProvider(accountId);
        for (GraphApi::Space *newSpace : newUnsyncedSpaces) {
            if (useFileProvider && VfsPluginManager::instance().preferredVfsModeForNewFolders() != Vfs::MacFileProvider) {
                qCWarning(lcFolderMan) << "Not adding a sync connection for newly discovered space" << newSpace->displayName()
                                       << ": the account uses the File Provider, which is not available. It is offered as unsynced instead";
                // as with the default theme: listed and counted, so the user can add it once the plugin is back
                // (spaces with a kept File Provider definition were taken out of newUnsyncedSpaces above)
                _unsyncedSpaces[accountId].insert(newSpace->id(), newSpace);
                continue;
            }
            qCInfo(lcFolderMan) << "Adding sync connection for newly discovered space" << newSpace->displayName();

            // I'm recycling the routine used in the folder wizard to add a new space from gui for now. No I don't
            // like it but I am out of steam trying to collate all these barely different methods of creating a folder
            // into something sensible right now - I will come back to it
            SyncConnectionDescription fwr;
            fwr.davUrl = newSpace->webDavUrl();
            fwr.spaceId = newSpace->id();
            if (useFileProvider) {
                // the local (stub) path is chosen in addFolderFromScratch
                fwr.useVirtualFiles = true;
            } else {
                const QString localDir(accountState->account()->defaultSyncRoot());
                const QString folderName = findGoodPathForNewSyncFolder(localDir, newSpace->displayName(), NewFolderType::SpacesFolder, accountId);
                fwr.localPath = folderName;
                fwr.useVirtualFiles = Utility::isWindows() ? VfsPluginManager::instance().isVfsPluginAvailable(Vfs::WindowsCfApi) : false;
            }
            fwr.displayName = newSpace->displayName();
            fwr.sortPriority = newSpace->sortPriority();

            addFolderFromGui(accountState, fwr);
        }
        newUnsyncedSpaces.clear();
    } else {
        for (auto *sp : std::as_const(newUnsyncedSpaces))
            _unsyncedSpaces[accountId].insert(sp->id(), sp);
    }

    emit unsyncedSpaceCountChanged(accountId, _unsyncedSpaces[accountId].count(), totalSpaceCount);
}

void FolderMan::onSpacesRemoved(const QUuid &accountId, QList<QString> spaceIds, int totalSpaceCount)
{
    if (!_unsyncedSpaces.contains(accountId) && !_folders.contains(accountId))
        return;

    for (const QString &id : std::as_const(spaceIds)) {
        _unsyncedSpaces[accountId].remove(id);

        if (_folders[accountId].contains(id)) {
            Folder *f = _folders[accountId][id];
            f->setAvailable(false);
        }
    }

    emit unsyncedSpaceCountChanged(accountId, _unsyncedSpaces[accountId].count(), totalSpaceCount);
}


bool FolderMan::ensureJournalGone(const QString &journalDbFile)
{
    // remove the old journal file
    while (QFile::exists(journalDbFile) && !QFile::remove(journalDbFile)) {
        qCWarning(lcFolderMan) << "Could not remove old db file at" << journalDbFile;
        int ret = QMessageBox::warning(nullptr, tr("Could not reset folder state"),
            tr("An old sync journal '%1' was found, "
               "but could not be removed. Please make sure "
               "that no application is currently using it.")
                .arg(QDir::fromNativeSeparators(QDir::cleanPath(journalDbFile))),
            QMessageBox::Retry | QMessageBox::Abort);
        if (ret == QMessageBox::Abort) {
            return false;
        }
    }
    return true;
}

bool FolderMan::ensureFilesystemSupported(const FolderDefinition &folderDefinition)
{
    if (Utility::isMac()) {
        QString filesystemType = FileSystem::fileSystemForPath(folderDefinition.localPath());
        if (filesystemType != QStringLiteral("apfs")) {
            QMessageBox::warning(nullptr, tr("Unsupported filesystem"), tr("On macOS, only the Apple File System is supported."), QMessageBox::Ok);

            return false;
        }
    }

    return true;
}

SocketApi *FolderMan::socketApi()
{
    return _socketApi.get();
}

void FolderMan::slotFolderSyncPauseChanged(Folder *f, bool paused)
{
    if (!f) {
        qCCritical(lcFolderMan) << "slotFolderSyncPaused called with empty folder";
        return;
    }

    if (!paused) {
        _disabledFolders.remove(f);
        if (f->canSync()) {
            scheduler()->enqueueFolder(f);
        }
    } else {
        _disabledFolders.insert(f);
    }
}

void FolderMan::slotFolderCanSyncChanged()
{
    Folder *f = qobject_cast<Folder *>(sender());
    OC_ASSERT(f);
    if (f->canSync()) {
        _socketApi->slotRegisterPath(f);
    } else {
        _socketApi->slotUnregisterPath(f);
    }
}

Folder *FolderMan::folder(const QUuid &accountId, const QString &spaceId) const
{
    if (_folders.contains(accountId) && _folders[accountId].contains(spaceId))
        return _folders[accountId][spaceId];

    return nullptr;
}

// maybe add a new arg for prio level
void FolderMan::scheduleFoldersForAccount(const QUuid &accountId)
{
    if (!_folders.contains(accountId))
        return;

    for (Folder *f : std::as_const(_folders[accountId])) {
        if (f && f->canSync())
            _scheduler->enqueueFolder(f);
    }
}

void FolderMan::scheduleAllFolders()
{
    QList<QUuid> accountIds = _folders.keys();
    for (const QUuid &id : std::as_const(accountIds))
        scheduleFoldersForAccount(id);
}

void FolderMan::slotSyncOnceFileUnlocks(const QString &path, FileSystem::LockMode mode)
{
    _lockWatcher->addFile(path, mode);
}

void FolderMan::slotIsConnectedChanged()
{
    AccountState *accountState(qobject_cast<AccountState *>(sender()));

    if (!accountState || !accountState->account())
        return;

    QString accountName = accountState->account()->displayNameWithHost();
    QUuid accountId = accountState->account()->uuid();

    if (accountState->isConnected()) {
        qCInfo(lcFolderMan) << "Account" << accountName << "connected, scheduling its folders";
        scheduleFoldersForAccount(accountId);
    } else {
        qCInfo(lcFolderMan) << "Account" << accountName
                            << "disconnected or paused, "
                               "terminating or descheduling sync folders";

        for (auto *f : std::as_const(_folders[accountId])) {
            if (f && f->isSyncRunning()) {
                f->slotTerminateSync(tr("Account disconnected or paused"));
            }
        }
    }
}

// only enable or disable foldermans will schedule and do syncs.
// this is not the same as Pause and Resume of folders.
void FolderMan::setSyncEnabled(bool enabled)
{
    if (enabled) {
        // We have things in our queue that were waiting for the connection to come back on.
        scheduler()->start();
    } else {
        scheduler()->stop();
    }
    qCInfo(lcFolderMan) << Q_FUNC_INFO << enabled;
    // force a redraw in case the network connect status changed
    Q_EMIT folderSyncStateChange(nullptr);
}

void FolderMan::slotRemoveFoldersForAccount(AccountState *accountState)
{
    if (accountState && accountState->account()) {
        // their settings are removed with the account
        _keptFileProviderSpaces.remove(accountState->account()->uuid());
    }
    if (!accountState || !accountState->account() || !_folders.contains(accountState->account()->uuid())) {
        return;
    }

    QSettings settings = ConfigFile::makeQSettings();
    QString accountGroup = QStringLiteral("Accounts/%1").arg(accountState->account()->groupIndex());
    settings.beginGroup(accountGroup);

    QUuid id = accountState->account()->uuid();
    // we always should emit before the folders have actually been deleted. consider renaming
    emit folderListChanged(id, {});

    for (const auto &f : std::as_const(_folders[id])) {
        disconnectAutoSave(f);
        removeFolderSettings(f->id(), settings);
        deleteFolderSync(f);
    }

    _folders.remove(id);
    _unsyncedSpaces.remove(id);
    // this is probably pointless but should not hurt
    emit unsyncedSpaceCountChanged(id, 0, 0);
}

void FolderMan::removeFolderSettings(const QByteArray &folderId, QSettings &settings)
{
    if (folderId.isEmpty()) {
        return;
    }
    QString id = QString::fromUtf8(folderId);
    if (id.isEmpty())
        return;
    settings.remove(QStringLiteral("Folders/%1").arg(id));
    settings.remove(QStringLiteral("Multifolders/%1").arg(id));
    settings.remove(QStringLiteral("FoldersWithPlaceholders/%1").arg(id));
}

void FolderMan::removeFolderSettings(Folder *folder)
{
    if (!folder)
        return;
    disconnectAutoSave(folder);
    QSettings settings = ConfigFile::makeQSettings();
    QString accountGroup = QStringLiteral("Accounts/%1").arg(folder->accountState()->account()->groupIndex());
    settings.beginGroup(accountGroup);
    removeFolderSettings(folder->id(), settings);
}

void FolderMan::slotServerVersionChanged(Account *account)
{
    if (!account || !_folders.contains(account->uuid()))
        return;

    // Pause folders if the server version is unsupported
    if (account->serverSupportLevel() == Account::ServerSupportLevel::Unsupported) {
        qCWarning(lcFolderMan) << "The server version is unsupported:" << account->capabilities().status().versionString()
                               << "pausing all folders on the account";

        for (auto &f : _folders[account->uuid()]) {
            f->setSyncPaused(true);
        }
    }
}

void FolderMan::slotFolderSyncStarted()
{
    auto f = qobject_cast<Folder *>(sender());
    OC_ASSERT(f);
    if (!f)
        return;

    qCInfo(lcFolderMan) << ">========== Sync started for folder [" << f->shortGuiLocalPath() << "] of account ["
                        << f->accountState()->account()->displayNameWithHost() << "] with remote [" << f->remoteUrl().toDisplayString() << "]";
}

/*
 * a folder indicates that its syncing is finished.
 * Start the next sync after the system had some milliseconds to breath.
 * This delay is particularly useful to avoid late file change notifications
 * (that we caused ourselves by syncing) from triggering another spurious sync.
 */
void FolderMan::slotFolderSyncFinished(const SyncResult &)
{
    auto f = qobject_cast<Folder *>(sender());
    OC_ASSERT(f);
    if (!f)
        return;

    qCInfo(lcFolderMan) << "<========== Sync finished for folder [" << f->shortGuiLocalPath() << "] of account ["
                        << f->accountState()->account()->displayNameWithHost() << "] with remote [" << f->remoteUrl().toDisplayString() << "]";
}

// consider moving this to FolderBuilder so we can "make" tests use it someday
bool FolderMan::validateFolderDefinition(const FolderDefinition &folderDefinition)
{
    if (folderDefinition.id().isEmpty() || folderDefinition.webDavUrl().isEmpty() || folderDefinition.journalPath().isEmpty()
        || !ensureFilesystemSupported(folderDefinition)) {
        qCWarning(lcFolderMan) << "Folder definition is missing required value(s). Folder cannot be created from this definition.";
        return false;
    }

    QString pathCheck = FolderManagementUtils::validateFolderPath(folderDefinition.localPath());
    if (!pathCheck.isEmpty()) {
        // does this warrant popping an error dialog?
        qCWarning(lcFolderMan) << "Folder definition path check failed with error: " << pathCheck << ". Folder cannot be created using this path.";
        return false;
    }
    return true;
}


Folder *FolderMan::addFolder(AccountState *accountState, const FolderDefinition &folderDefinition)
{
    if (!accountState || !accountState->account())
        return nullptr;

    if (!validateFolderDefinition(folderDefinition)) {
        qCWarning(lcFolderMan) << "Folder Definition validation failed for folder" << folderDefinition.localPath();
        return nullptr;
    }

    QUuid accountId = accountState->account()->uuid();

    if (Folder *f = folder(accountId, folderDefinition.spaceId())) {
        qCWarning(lcFolderMan) << "Trying to add new folder for " << folderDefinition.localPath() << "but it already exists in folder list";
        return f;
    }

    FolderBuilder builder(folderDefinition);
    auto folder = builder.buildFolder(accountState, _ignoreHiddenFiles, _moveToTrash, this);

    if (!folder) {
        qCWarning(lcFolderMan) << "Unable to create Folder for " << folderDefinition.localPath() << " with spaceId " << folderDefinition.spaceId();
        return nullptr;
    }

    qCInfo(lcFolderMan) << "Adding folder to Folder Map " << folder << folder->path();
    QString spaceId = folder->spaceId();
    // always add the folder even if it had a setup error - future add special handling for incomplete folders if possible
    _folders[accountId].insert(spaceId, folder);

    if (folder->syncPaused()) {
        _disabledFolders.insert(folder);
    }

    if (!folder->hasSetupError()) {
        connectFolder(folder);
        Q_EMIT folderSyncStateChange(folder);
    }

    return folder;
}

void FolderMan::connectFolder(Folder *folder)
{
    // See matching disconnects in disconnectFolder().
    if (folder && !folder->hasSetupError()) {
        // the shell integration of a folder whose vfs doesn't use the sync engine is the plugin's: no socket api for it
        const bool usesSocketApi = folder->vfs().usesSyncEngine();
        if (usesSocketApi) {
            connect(folder, &Folder::syncStateChange, _socketApi.get(), [folder, this] { _socketApi->slotUpdateFolderView(folder); });
        }
        connect(folder, &Folder::syncStarted, this, &FolderMan::slotFolderSyncStarted);
        connect(folder, &Folder::syncFinished, this, &FolderMan::slotFolderSyncFinished);
        connect(folder, &Folder::syncStateChange, this, [folder, this] { Q_EMIT folderSyncStateChange(folder); });
        connect(folder, &Folder::syncPausedChanged, this, &FolderMan::slotFolderSyncPauseChanged);
        if (usesSocketApi) {
            connect(folder, &Folder::canSyncChanged, this, &FolderMan::slotFolderCanSyncChanged);
        }
        // format wants to move the pointer "*" one space away from the type which = clazy not normalized sig warning
        // clang-format off
        connect(folder, SIGNAL(syncPausedChanged(Folder*,bool)), this, SLOT(saveFolder(Folder*)));
        connect(folder, SIGNAL(vfsModeChanged(Folder*,Vfs::Mode)), this, SLOT(saveFolder(Folder*)));
        // clang-format on

        if (usesSocketApi) {
            connect(folder->syncEngine(), &SyncEngine::fileStatusChanged, _socketApi.get(), &SocketApi::broadcastStatusPushMessage);

            registerFolderWithSocketApi(folder);
        } else {
            // its backend state reaches the GUI with the folder's syncStateChange(); what "free up space" could not remove, here
            connect(&folder->vfs(), &Vfs::evictionsFailed, this,
                [folder, this](const QString &relFilePath, int count) { Q_EMIT evictionsFailed(folder, relFilePath, count); });
        }
    }
}

void FolderMan::disconnectAutoSave(Folder *folder)
{
    // clang-format off
    disconnect(folder, SIGNAL(syncPausedChanged(Folder*,bool)), this, SLOT(saveFolder(Folder*)));
    disconnect(folder, SIGNAL(vfsModeChanged(Folder*,Vfs::Mode)), this, SLOT(saveFolder(Folder*)));
    // clang-format on  
}

void FolderMan::disconnectFolder(Folder *folder)
{
    if (folder && !folder->hasSetupError()) {
        // nothing was registered or connected to the socket api for a folder whose vfs doesn't use the sync engine, see connectFolder()
        const bool usesSocketApi = folder->vfs().usesSyncEngine();
        if (usesSocketApi) {
            _socketApi->slotUnregisterPath(folder);

            disconnect(folder, nullptr, _socketApi.get(), nullptr);
        }
        disconnect(folder, nullptr, this, nullptr);
        disconnect(folder->syncEngine(), nullptr, folder, nullptr);
        if (usesSocketApi) {
            disconnect(
                folder->syncEngine(), &SyncEngine::fileStatusChanged, _socketApi.get(), &SocketApi::broadcastStatusPushMessage);
        } else {
            disconnect(&folder->vfs(), &Vfs::evictionsFailed, this, nullptr);
        }
        disconnect(folder, nullptr, folder->syncEngine(), nullptr);
    }
}

void FolderMan::saveFolder(Folder *folder, QSettings &settings)
{
    Q_ASSERT(settings.group() == QStringLiteral("Accounts"));

    auto strId = QString::fromUtf8(folder->id());
    QString targetGroup = QStringLiteral("%1/Folders/%2").arg(folder->accountState()->account()->groupIndex(), strId);
    settings.beginGroup(targetGroup);
    FolderDefinition::save(settings, folder->definition());
    settings.endGroup();
}

void FolderMan::saveFolder(Folder *folder)
{
    QSettings settings = ConfigFile::makeQSettings();
    settings.beginGroup("Accounts");
    saveFolder(folder, settings);
}

Folder *FolderMan::folderForPath(const QString &path, QString *relativePath) const
{
    QString absolutePath = QDir::cleanPath(path) + QLatin1Char('/');

    for (Folder *folder : folders()) {
        const QString folderPath = folder->cleanPath() + QLatin1Char('/');

        if (absolutePath.startsWith(folderPath, (Utility::isWindows() || Utility::isMac()) ? Qt::CaseInsensitive : Qt::CaseSensitive)) {
            if (relativePath) {
                *relativePath = absolutePath.mid(folderPath.length());
                relativePath->chop(1); // we added a '/' above
            }
            return folder;
        }
    }

    if (relativePath)
        relativePath->clear();
    return nullptr;
}

void FolderMan::removeFolderFromGui(Folder *f)
{
    Q_ASSERT(f->accountState() && f->accountState()->account());

    QUuid accountId = f->accountState()->account()->uuid();
    emit folderRemoved(accountId, f);
    if (f->isAvailable())
    {
        _unsyncedSpaces[accountId].insert(f->spaceId(), f->space());
        emit unsyncedSpaceCountChanged(accountId, _unsyncedSpaces[accountId].count(), f->accountState()->account()->spacesManager()->spacesCount());
    }
    removeFolderSettings(f);
    deleteFolderSync(f);
}

void FolderMan::forceFolderSync(Folder *f)
{
    if (!f)
        return;
    // Prevent new sync starts
    _scheduler->stop();

    // Terminate and reschedule any running sync
    // todo #50: evaluate whether it really makes sense to cancel folders that are ALREADY in sync - this makes no sense to me.
    // also should this be responsibility of the sync scheduler? It knows which folder is currently syncing so it could
    // cancel it directly without having to iterate ALL the folders.
    for (auto *folder : folders()) {
        if (folder->isSyncRunning()) {
            folder->slotTerminateSync(tr("User triggered force sync"));
            _scheduler->enqueueFolder(folder);
        }
    }

    f->wipeErrorBlacklist(); // issue #6757
    f->nextSyncForceFullLocalDiscovery(); // ensure we don't forget about local errors

    // Insert the selected folder at the front of the queue
    // this should not be a direct call, just signal a request. When that time comes move the prio enum to an independent location to avoid
    // caller deps on the scheduler
    _scheduler->enqueueFolder(f, SyncScheduler::Priority::High);

    // Restart scheduler
    _scheduler->start();
}

void FolderMan::deleteFolderSync(Folder *f)
{
    if (!f) 
        return;
    
    if (! (f->accountState() && f->accountState()->account() && _folders.contains(f->accountState()->account()->uuid())))
        return;


    qCInfo(lcFolderMan) << "Removing " << f->path();

    const bool currentlyRunning = f->isSyncRunning();
    if (currentlyRunning) {
        // abort the sync now
        f->slotTerminateSync(tr("Folder is about to be removed"));
    }

    // this prevents any new sync from starting
    f->setSyncPaused(true);

    // this function includes the stuff to remove the database files.
    f->wipeForRemoval();

    _folders[f->accountState()->account()->uuid()].remove(f->spaceId());

    disconnectFolder(f);

    f->deleteLater();
}

QString FolderMan::getBackupName(QString fullPathName) const
{
    if (fullPathName.endsWith(QLatin1String("/")))
        fullPathName.chop(1);

    if (fullPathName.isEmpty())
        return QString();

    QString newName = fullPathName + tr(" (backup)");
    QFileInfo fi(newName);
    int cnt = 2;
    do {
        if (fi.exists()) {
            newName = fullPathName + tr(" (backup %1)").arg(cnt++);
            fi.setFile(newName);
        }
    } while (fi.exists());

    return newName;
}

void FolderMan::setDirtyProxy()
{
    for (auto *f : folders()) {
        if (f) {
            if (f->accountState() && f->accountState()->account() && f->accountState()->account()->accessManager()) {
                // Need to do this so we do not use the old determined system proxy
                f->accountState()->account()->accessManager()->setProxy(QNetworkProxy(QNetworkProxy::DefaultProxy));
            }
        }
    }
}

// QFileInfo::canonicalPath returns an empty string if the file does not exist.
// This function also works with files that does not exist and resolve the symlinks in the
// parent directories.
static QString canonicalPath(const QString &path)
{
    QFileInfo selFile(path);
    if (!selFile.exists()) {
        const auto parentPath = selFile.dir().path();

        // It's possible for the parentPath to match the path
        // (possibly we've arrived at a non-existant drive root on Windows)
        // and recursing would be fatal.
        if (parentPath == path) {
            return path;
        }

        return canonicalPath(parentPath) + QLatin1Char('/') + selFile.fileName();
    }
    return selFile.canonicalFilePath();
}

static QString checkPathForSyncRootMarkingRecursive(const QString &path, FolderMan::NewFolderType folderType, const QUuid &accountUuid)
{
    // First do basic checks if this path is usable
    const QFileInfo selectedPathInfo(path);
    if (!selectedPathInfo.isDir()) {
        return FolderMan::tr("The selected path is not a folder.");
    }

    if (FolderManagementUtils::numberOfSyncJournals(selectedPathInfo.filePath()) != 0) {
        return FolderMan::tr("The folder %1 is used in a folder sync connection.").arg(QDir::toNativeSeparators(selectedPathInfo.filePath()));
    }

    // Check for sync root markings in this folder
    std::pair<QString, QUuid> existingTags = Utility::getDirectorySyncRootMarkings(path);
    if (!existingTags.first.isEmpty()) {
        if (existingTags.first != Theme::instance()->orgDomainName()) {
            // another application uses this as spaces root folder
            return FolderMan::tr("Folder '%1' is already in use by application %2.").arg(path, existingTags.first);
        }

        // Looks good, it's our app, let's check the account tag:
        switch (folderType) {
        case FolderMan::NewFolderType::SpacesFolder:
            if (existingTags.second == accountUuid) {
                // Nice, that's what we like, the sync root for our account in our app. No error, and we don't need to check the parent folders.
                return {};
            }
            [[fallthrough]];
        case FolderMan::NewFolderType::SpacesSyncRoot:
            // It's our application but we don't want to create a spaces folder, so it must be another space root
            return FolderMan::tr("Folder '%1' is already in use by another account.").arg(path);
        }
    }

    // This folder is ok, but check the parent folders if they are used

    QString parent = QFileInfo(path).path();
    if (parent == path) { // root dir, stop recursing
        return {};
    }

    return checkPathForSyncRootMarkingRecursive(parent, folderType, accountUuid);
}

/*
 * with spaces:
 *  - spaces sync root not in syncdb folder
 *  - spaces sync root not in another spaces sync root
 *
 *  - space not in syncdb folder
 *  - space *can* be in sync root
 *  - space not in spaces sync root of other account (check with account uuid)
 */
QString FolderMan::checkPathValidity(const QString &path, NewFolderType folderType, const QUuid &accountUuid) const
{
    // Do checks against existing folders. This catches cases where:
    // - the user deleted a folder from the filesystem, but there is still a folder sync connection in the configuration
    // - check if this folder contains other folders for spaces
    // If so, error out.
    const auto cs = Utility::fsCaseSensitivity();
    const QString userDir = QDir::cleanPath(canonicalPath(path)) + QLatin1Char('/');
    for (auto f : folders()) {
        const QString folderDir = QDir::cleanPath(canonicalPath(f->path())) + QLatin1Char('/');
        if (QString::compare(folderDir, userDir, cs) == 0) {
            return tr("There is already a sync from the server to this local folder.");
        }
        if (FileSystem::isChildPathOf(folderDir, userDir)) {
            return tr("The local folder %1 already contains a folder used in a folder sync connection.")
                .arg(QDir::toNativeSeparators(path));
        }

        if (FileSystem::isChildPathOf(userDir, folderDir)) {
            return tr("The local folder %1 is already contained in a folder used in a folder sync connection.")
                .arg(QDir::toNativeSeparators(path));
        }
    }

    // Now run filesystem based checks
    return findExistingFolderAndCheckValidity(path, folderType, accountUuid);
}

QString FolderMan::findExistingFolderAndCheckValidity(const QString &path, NewFolderType folderType, const QUuid &accountUuid)
{
    if (path.isEmpty()) {
        return tr("No valid folder selected.");
    }

#ifdef Q_OS_WIN
    QNtfsPermissionCheckGuard ntfs_perm;
#endif

    auto pathLengthCheck = FolderManagementUtils::checkPathLength(path);
    if (!pathLengthCheck.isEmpty()) {
        return pathLengthCheck;
    }

    // If this is a new folder, recurse up to the first parent that exists, to see if we can use that to create a new folder
    const QFileInfo selectedPathInfo(path);
    if (!selectedPathInfo.exists()) {
        const QString parentPath = selectedPathInfo.path();
        if (parentPath != path) {
            return findExistingFolderAndCheckValidity(parentPath, folderType, accountUuid);
        }
        return tr("The selected path does not exist.");
    }

    // At this point we have an existing folder, so check if we can create files/folders here.
    // Note: we don't need to write to any parent, so we don't need to check writablility when traversing the parents.
    if (!selectedPathInfo.isWritable()) {
        return tr("You have no permission to write to the selected folder.");
    }

    // Now check if none of the parents is already used.
    return checkPathForSyncRootMarkingRecursive(canonicalPath(path), folderType, accountUuid);
}

QString FolderMan::findGoodPathForNewSyncFolder(
    const QString &basePath, const QString &newFolder, FolderMan::NewFolderType folderType, const QUuid &accountUuid) const
{
    // reserve extra characters to allow appending of a number
    const QString normalisedPath = FileSystem::createPortableFileName(basePath, FileSystem::pathEscape(newFolder), std::string_view(" (100)").size());

    // If the parent folder is a sync folder or contained in one, we can't
    // possibly find a valid sync folder inside it.
    // Example: Someone syncs their home directory. Then ~/foobar is not
    // going to be an acceptable sync folder path for any value of foobar.
    if (folderForPath(QFileInfo(normalisedPath).canonicalPath())) {
        // Any path with that parent is going to be unacceptable,
        // so just keep it as-is.
        return canonicalPath(normalisedPath);
    }
    // Count attempts and give up eventually
    {
        QString folder = normalisedPath;
        for (int attempt = 2; attempt <= 100; ++attempt) {
            if (!QFileInfo::exists(folder) && checkPathValidity(folder, folderType, accountUuid).isEmpty()) {
                return canonicalPath(folder);
            }
            folder = normalisedPath + QStringLiteral(" (%1)").arg(attempt);
        }
    }
    // we failed to find a non existing path
    return canonicalPath(normalisedPath);
}

bool FolderMan::ignoreHiddenFiles() const
{
    return _ignoreHiddenFiles;
}

void FolderMan::setIgnoreHiddenFiles(bool ignore)
{
    if (ignore == _ignoreHiddenFiles) {
        return;
    }

    setSyncEnabled(false);
    auto settings = ConfigFile::makeQSettings();
    settings.setValue(IgnoreHiddenFilesKey, ignore);
    _ignoreHiddenFiles = ignore;

    // This should be done through a signal-slot connection. However, this has to wait until the
    // engine is passed to the folder (so we can connect the signal/slot) instead of the folder
    // creating it. See the todo in the Folder constructor.
    for (Folder *folder : folders()) {
        if (folder->canSync()) {
            folder->syncEngine()->setIgnoreHiddenFiles(ignore);
        }
    }

    setSyncEnabled(true);
}

bool FolderMan::moveToTrash() const
{
    return _moveToTrash;
}

void FolderMan::updateMoveToTrash(bool trashIt)
{
    if (_moveToTrash == trashIt)
        return;

    setSyncEnabled(false);
    _moveToTrash = trashIt;
    auto settings = ConfigFile::makeQSettings();
    settings.setValue(MoveToTrashKey, _moveToTrash);
    
    for (auto *f : folders()) {
        if (f) {
            f->setMoveToTrash(_moveToTrash);
        }
    }
    setSyncEnabled(true);
}

bool FolderMan::isSpaceSynced(GraphApi::Space *space) const
{
    // a kept File Provider definition is the space's folder, it just couldn't be loaded
    return (space && (folder(space->accountId(), space->id()) != nullptr || hasKeptFileProviderDefinition(space->accountId(), space->id())));
}

bool FolderMan::accountUsesFileProvider(const QUuid &accountId) const
{
    AccountState *accountState = AccountManager::instance()->accountState(accountId);
    const QString accountGroup = accountState && accountState->account() ? QStringLiteral("Accounts/%1").arg(accountState->account()->groupIndex()) : QString();
    const QString key = accountGroup + QLatin1Char('/') + accountVirtualFilesModeC();
    if (!accountGroup.isEmpty() && Vfs::modeFromString(ConfigFile::makeQSettings().value(key).toString()) == Vfs::MacFileProvider) {
        return true;
    }

    // an account from before the key: its File Provider folders, loaded or kept, decide
    const auto accountFolders = _folders.value(accountId);
    const bool hasFileProviderFolder = !_keptFileProviderSpaces.value(accountId).isEmpty()
        || std::any_of(accountFolders.cbegin(), accountFolders.cend(),
            [](Folder *f) { return f->definition().virtualFilesMode() == Vfs::MacFileProvider; });
    if (hasFileProviderFolder && !accountGroup.isEmpty()) {
        qCInfo(lcFolderMan) << "Account" << accountId << "has File Provider folders: persisting that it uses the File Provider";
        ConfigFile::makeQSettings().setValue(key, Utility::enumToString(Vfs::MacFileProvider));
    }
    return hasFileProviderFolder;
}

void FolderMan::setAccountUsesFileProvider(AccountState *accountState, bool uses)
{
    if (!accountState || !accountState->account()) {
        return;
    }
    auto settings = ConfigFile::makeQSettings();
    settings.beginGroup(QStringLiteral("Accounts/%1").arg(accountState->account()->groupIndex()));
    if (uses) {
        settings.setValue(accountVirtualFilesModeC(), Utility::enumToString(Vfs::MacFileProvider));
    } else {
        settings.remove(accountVirtualFilesModeC());
    }
}

bool FolderMan::hasKeptFileProviderDefinition(const QUuid &accountId, const QString &spaceId) const
{
    return _keptFileProviderSpaces.value(accountId).contains(spaceId);
}

FolderMan::VirtualFilesSwitch FolderMan::virtualFilesSwitch(const QUuid &accountId) const
{
    if (accountUsesFileProvider(accountId)) {
        return VirtualFilesSwitch::ToClassic;
    }
    if (VfsPluginManager::instance().preferredVfsModeForNewFolders() == Vfs::MacFileProvider) {
        return VirtualFilesSwitch::ToFileProvider;
    }
    return VirtualFilesSwitch::None;
}

bool FolderMan::isAccountReadyForSync(AccountState *accountState) const
{
    if (_accountReadyForSyncCheck) {
        return _accountReadyForSyncCheck(accountState);
    }
    return accountState->readyForSync();
}

void FolderMan::setAccountReadyForSyncCheckForTesting(std::function<bool(AccountState *)> check)
{
    _accountReadyForSyncCheck = std::move(check);
}

QString FolderMan::finalSyncBlocker(Folder *f) const
{
    if (f->syncPaused()) {
        return tr("Synchronization of the folder %1 is paused. Resume it, then try again.").arg(f->displayName());
    }
    if (!f->isAvailable()) {
        return tr("The folder %1 is no longer available on the server. Remove it, then try again.").arg(f->displayName());
    }
    if (f->hasSetupError() || !f->isReady()) {
        return tr("The folder %1 can't be synchronized right now. Try again later.").arg(f->displayName());
    }
    return {};
}

QString FolderMan::switchToFileProviderBlocker(const QUuid &accountId) const
{
    // the classic folders are removed after a final sync of each of them: one that can't sync would leave its changes behind in the
    // unsynced copy
    AccountState *accountState = AccountManager::instance()->accountState(accountId);
    if (!accountState || !accountState->account()) {
        return tr("The account is not available.");
    }
    if (!isAccountReadyForSync(accountState)) {
        return tr("The account is not connected. Its folders are synchronized one last time before switching to virtual files, so "
                  "that no local change is left behind: connect the account, then try again.");
    }
    const auto accountFolders = _folders.value(accountId);
    for (Folder *f : accountFolders) {
        const QString blocker = finalSyncBlocker(f);
        if (!blocker.isEmpty()) {
            return blocker;
        }
    }
    return {};
}

QString FolderMan::switchToClassicBlocker(const QUuid &accountId) const
{
    // removing the File Provider folders is what removes the domain, the store and the stubs: only the plugin can do that
    if (!VfsPluginManager::instance().isVfsPluginAvailable(Vfs::MacFileProvider)
        || VfsPluginManager::instance().preferredVfsModeForNewFolders() != Vfs::MacFileProvider) {
        return tr("Virtual files can't be switched off with this version of %1: it can't load the macOS File Provider, which has to "
                  "remove the account's files from Finder.")
            .arg(Theme::instance()->appNameGUI());
    }
    if (!_keptFileProviderSpaces.value(accountId).isEmpty()) {
        return tr("Virtual files can't be switched off while some of the account's %1 could not be loaded. Restart %2, then try again.")
            .arg(CommonStrings::spaces(), Theme::instance()->appNameGUI());
    }
    return {};
}

struct FolderMan::PendingFileProviderSwitch
{
    struct FinalSync
    {
        // Pending: a sync must still run (eg the folder was queued again); Done: its last sync ended the final sync
        enum class State { Pending, Running, Done };
        State state = State::Pending;
        // a sync of the folder started since the switch was requested is running
        bool syncing = false;
        int runs = 0;
        // a follow-up for a file too young to upload is scheduled
        bool followUpScheduled = false;
        // the running sync reported an item that is neither synced nor only local
        bool runFailed = false;
        // ignored files and conflict copies its syncs reported, absolute paths
        QSet<QString> localOnly;
    };

    QPointer<AccountState> accountState;
    std::function<void(const VirtualFilesSwitchResult &)> done;
    // the account's folders when the switch was requested
    QHash<Folder *, FinalSync> finalSyncs;
    // owns every connection and the timers: deleting it ends them
    std::unique_ptr<QObject> context = std::make_unique<QObject>();
    QTimer *quietTimer = nullptr;
    QTimer *stallTimer = nullptr;

    bool all(FinalSync::State state) const
    {
        return std::all_of(finalSyncs.cbegin(), finalSyncs.cend(), [state](const FinalSync &s) { return s.state == state; });
    }

    // the quiet period runs while every final sync is done, the stall timeout while one is waiting to start and none runs
    void updateTimers()
    {
        if (all(FinalSync::State::Done)) {
            stallTimer->stop();
            if (!quietTimer->isActive()) {
                qCInfo(lcFolderMan) << "Final syncs done, waiting" << quietTimer->interval() << "ms for changes";
                quietTimer->start();
            }
            return;
        }
        quietTimer->stop();
        if (std::any_of(finalSyncs.cbegin(), finalSyncs.cend(), [](const FinalSync &s) { return s.syncing; })) {
            stallTimer->stop();
        } else {
            stallTimer->start();
        }
    }
};

std::chrono::milliseconds FolderMan::fileProviderSwitchQuietPeriod = 5s;
std::chrono::milliseconds FolderMan::fileProviderSwitchStallTimeout = 10min;

void FolderMan::switchAccountToFileProviderAfterFinalSync(AccountState *accountState, std::function<void(const VirtualFilesSwitchResult &)> done)
{
    // like every other outcome, a refusal is reported from the event loop
    const auto refuse = [this, &done](const QString &error) {
        QTimer::singleShot(0, this, [done = std::move(done), error] { done({error, {}, {}, {}, 0}); });
    };
    if (!accountState || !accountState->account() || !accountState->account()->spacesManager()) {
        refuse(tr("The account is not available."));
        return;
    }
    const QUuid accountId = accountState->account()->uuid();
    if (virtualFilesSwitch(accountId) != VirtualFilesSwitch::ToFileProvider) {
        refuse(tr("Virtual files are not available for this account."));
        return;
    }
    if (_pendingFileProviderSwitches.contains(accountId)) {
        refuse(tr("The account is already switching to virtual files."));
        return;
    }
    if (!accountState->account()->spacesManager()->isReady()) {
        refuse(tr("The account's %1 are not known yet. Try again once the account is connected.").arg(CommonStrings::spaces()));
        return;
    }
    const QString blocker = switchToFileProviderBlocker(accountId);
    if (!blocker.isEmpty()) {
        refuse(blocker);
        return;
    }

    qCInfo(lcFolderMan) << "Switching account" << accountId << "to the File Provider: final sync of its folders first";
    using FinalSync = PendingFileProviderSwitch::FinalSync;
    auto pending = std::make_shared<PendingFileProviderSwitch>();
    pending->accountState = accountState;
    pending->done = std::move(done);
    QObject *context = pending->context.get();
    pending->quietTimer = new QTimer(context);
    pending->quietTimer->setSingleShot(true);
    pending->quietTimer->setInterval(fileProviderSwitchQuietPeriod);
    connect(pending->quietTimer, &QTimer::timeout, this, [this, accountId] {
        auto p = _pendingFileProviderSwitches.value(accountId);
        if (!p) {
            return;
        }
        // a folder still queued (eg for a change the watcher reported during its last sync, put behind other syncs) has a sync
        // to run first: that one ends its final sync, ahead of everything else
        bool queued = false;
        const auto folders = p->finalSyncs.keys();
        for (Folder *f : folders) {
            if (_folders.value(accountId).values().contains(f) && _scheduler->isQueued(f)) {
                qCInfo(lcFolderMan) << "Folder" << f->displayName() << "is queued again, waiting for its sync before switching";
                queued = true;
                // marks it pending, see folderEnqueued
                _scheduler->enqueueFolder(f, SyncScheduler::Priority::High);
                if (!_pendingFileProviderSwitches.contains(accountId)) {
                    return;
                }
            }
        }
        if (queued) {
            p->updateTimers();
            return;
        }
        // the folder watchers batch their changes for a while: what they hold now must not be left behind either
        for (auto it = p->finalSyncs.keyBegin(); it != p->finalSyncs.keyEnd(); ++it) {
            Folder *f = *it;
            if (!_folders.value(accountId).values().contains(f)) {
                continue;
            }
            const QString name = f->displayName();
            if (f->flushPendingLocalChanges()) {
                // usually already stopped by the change report
                finishSwitchToFileProvider(accountId, tr("Files in the folder %1 changed after it was synchronized.").arg(name));
            }
            if (!_pendingFileProviderSwitches.contains(accountId)) {
                return;
            }
        }
        finishSwitchToFileProvider(accountId, {});
    });
    pending->stallTimer = new QTimer(context);
    pending->stallTimer->setSingleShot(true);
    pending->stallTimer->setInterval(fileProviderSwitchStallTimeout);
    connect(pending->stallTimer, &QTimer::timeout, this, [this, accountId] {
        finishSwitchToFileProvider(accountId, tr("The final synchronization of the account's folders did not start."));
    });
    connect(accountState, &AccountState::isConnectedChanged, context, [this, accountId, accountState] {
        if (!isAccountReadyForSync(accountState)) {
            finishSwitchToFileProvider(accountId, tr("The account is no longer connected."));
        }
    });
    // whatever queues one of the folders (the watcher, a follow-up, the etag watcher, this switch): its next sync must run
    // before the switch, and look at every local file
    connect(_scheduler, &SyncScheduler::folderEnqueued, context, [this, accountId](Folder *f) {
        auto p = _pendingFileProviderSwitches.value(accountId);
        if (!p || !p->finalSyncs.contains(f)) {
            return;
        }
        f->nextSyncForceFullLocalDiscovery();
        p->finalSyncs[f].state = FinalSync::State::Pending;
        p->updateTimers();
    });
    _pendingFileProviderSwitches.insert(accountId, pending);

    const auto accountFolders = foldersForAccount(accountId);
    for (Folder *f : accountFolders) {
        pending->finalSyncs.insert(f, {});
        const QString name = f->displayName();
        const QString folderPath = f->path();

        connect(f, &Folder::syncStarted, context, [this, accountId, f, name] {
            auto p = _pendingFileProviderSwitches.value(accountId);
            if (!p) {
                // already finished, its connections end soon
                return;
            }
            // the first one, or one right after it (eg for the changes seen when it started): all part of the final sync
            auto &s = p->finalSyncs[f];
            if (++s.runs > maxFinalSyncRuns) {
                finishSwitchToFileProvider(accountId, tr("The folder %1 keeps changing.").arg(name));
                return;
            }
            s.state = FinalSync::State::Running;
            s.syncing = true;
            s.runFailed = false;
            p->updateTimers();
        });
        connect(f->syncEngine(), &SyncEngine::itemCompleted, context, [this, accountId, f, folderPath](const SyncFileItemPtr &item) {
            auto p = _pendingFileProviderSwitches.value(accountId);
            if (!p) {
                return;
            }
            auto &s = p->finalSyncs[f];
            if (!s.syncing) {
                return;
            }
            if (item->_status == SyncFileItem::Conflict && item->instruction() == CSYNC_INSTRUCTION_CONFLICT) {
                // A conflict of this sync: the item is the original, which has the server's content now. What the user saved
                // is in the conflict copy, named in the journal's conflict records by its base (any older copy of it, too).
                const QByteArray base = item->_file.toUtf8();
                SyncJournalDb *journal = f->journalDb();
                bool copyFound = false;
                for (const auto &copy : journal->conflictRecordPaths()) {
                    const QString copyPath = folderPath + QString::fromUtf8(copy);
                    if (journal->conflictRecord(copy).initialBasePath == base && QFileInfo::exists(copyPath)) {
                        s.localOnly.insert(copyPath);
                        copyFound = true;
                    }
                }
                if (!copyFound) {
                    // better the original than nothing: the user has to look there
                    qCWarning(lcFolderMan) << "No conflict copy found for" << item->_file;
                    s.localOnly.insert(folderPath + item->destination());
                }
            } else if (item->_status == SyncFileItem::FileIgnored || item->_status == SyncFileItem::Conflict) {
                // an ignored file, or an older conflict copy (the item is the copy)
                s.localOnly.insert(folderPath + item->destination());
            } else if (Progress::isWarningKind(item->_status)) {
                s.runFailed = true;
            }
        });
        connect(f, &Folder::syncFinished, context, [this, accountId, f, name](const SyncResult &result) {
            auto p = _pendingFileProviderSwitches.value(accountId);
            if (!p) {
                return;
            }
            auto &s = p->finalSyncs[f];
            if (!s.syncing) {
                // a sync that started before the switch was requested
                return;
            }
            // The scheduler starts the folder's next sync from this same signal, possibly before this slot runs: then that one
            // ends the final sync (Folder::startSync resets the result, which result refers to).
            const auto current = f->syncResult().status();
            if (current == SyncResult::Undefined || current == SyncResult::SyncPrepare || current == SyncResult::SyncRunning) {
                return;
            }
            s.syncing = false;
            if (result.status() != SyncResult::Success && result.status() != SyncResult::Problem) {
                finishSwitchToFileProvider(accountId, tr("The folder %1 could not be synchronized completely.").arg(name));
                return;
            }
            if (f->syncEngine()->isAnotherSyncNeeded()) {
                // eg a file too young to upload: a follow-up once it is old enough must end the final sync (scheduled here, the
                // folder stops scheduling its own after a few in a row)
                f->nextSyncForceFullLocalDiscovery();
                s.state = FinalSync::State::Pending;
                if (!s.followUpScheduled) {
                    s.followUpScheduled = true;
                    // the age is checked in whole seconds
                    QTimer::singleShot(SyncEngine::minimumFileAgeForUpload + 2s, p->context.get(), [this, accountId, f] {
                        auto p = _pendingFileProviderSwitches.value(accountId);
                        if (!p) {
                            return;
                        }
                        auto &s = p->finalSyncs[f];
                        s.followUpScheduled = false;
                        if (s.state == FinalSync::State::Pending) {
                            _scheduler->enqueueFolder(f, SyncScheduler::Priority::High);
                        }
                    });
                }
            } else if (s.runFailed) {
                // Problem is only fine with nothing but ignored files and conflict copies, which stay in the unsynced copy and
                // are reported
                finishSwitchToFileProvider(accountId, tr("The folder %1 could not be synchronized completely.").arg(name));
                return;
            } else if (s.state == FinalSync::State::Pending || _scheduler->isQueued(f)) {
                // queued again meanwhile (eg for a change the watcher reported during this sync): that sync ends the final sync
                s.state = FinalSync::State::Pending;
                if (!_scheduler->isQueued(f)) {
                    _scheduler->enqueueFolder(f, SyncScheduler::Priority::High);
                }
            } else if (f->syncEngine()->lastLocalDiscoveryStyle() != LocalDiscoveryStyle::FilesystemOnly) {
                // a sync that read the database for part of the folder proves nothing about the rest (a file whose upload
                // was put off can be missing from its list): only one that looked at every local file ends the final sync
                f->nextSyncForceFullLocalDiscovery();
                s.state = FinalSync::State::Pending;
                _scheduler->enqueueFolder(f, SyncScheduler::Priority::High);
            } else {
                s.state = FinalSync::State::Done;
            }
            p->updateTimers();
        });
        // a real change the folder watcher reports (SyncEngine::pathTouched) after the folder's last sync
        connect(f->syncEngine(), &SyncEngine::fileStatusChanged, context, [this, accountId, f, name](const QString &, SyncFileStatus status) {
            auto p = _pendingFileProviderSwitches.value(accountId);
            if (p && p->finalSyncs.value(f).state == FinalSync::State::Done && status.tag() == SyncFileStatus::StatusSync) {
                finishSwitchToFileProvider(accountId, tr("Files in the folder %1 changed after it was synchronized.").arg(name));
            }
        });
        // eg paused, its space gone: the scheduler drops it
        connect(f, &Folder::canSyncChanged, context, [this, accountId, f] {
            const QString blocker = finalSyncBlocker(f);
            if (!blocker.isEmpty()) {
                finishSwitchToFileProvider(accountId, blocker);
            }
        });
        connect(f, &Folder::syncPausedChanged, context, [this, accountId, name](Folder *, bool paused) {
            if (paused) {
                finishSwitchToFileProvider(accountId, tr("Synchronization of the folder %1 was paused.").arg(name));
            }
        });
        connect(f, &QObject::destroyed, context, [this, accountId, name] {
            finishSwitchToFileProvider(accountId, tr("The folder %1 was removed.").arg(name));
        });
    }

    pending->updateTimers();
    // like "sync now": ahead of everything else, and with a full local discovery so no local file is missed
    for (Folder *f : accountFolders) {
        f->nextSyncForceFullLocalDiscovery();
        _scheduler->enqueueFolder(f, SyncScheduler::Priority::High);
    }
    _scheduler->start();
}

bool FolderMan::isSwitchingToFileProvider(const QUuid &accountId) const
{
    return _pendingFileProviderSwitches.contains(accountId);
}

void FolderMan::cancelSwitchToFileProvider(const QUuid &accountId)
{
    finishSwitchToFileProvider(accountId, tr("It was cancelled."));
}

void FolderMan::finishSwitchToFileProvider(const QUuid &accountId, const QString &abortReason)
{
    auto pending = _pendingFileProviderSwitches.take(accountId);
    if (!pending) {
        return;
    }
    // this may run in one of its connections: delete them later
    pending->context.release()->deleteLater();

    VirtualFilesSwitchResult result;
    if (!abortReason.isEmpty()) {
        qCInfo(lcFolderMan) << "Not switching account" << accountId << "to the File Provider:" << abortReason;
        result.error = tr("The account was not switched to virtual files, nothing changed. %1").arg(abortReason);
    } else if (!pending->accountState) {
        result.error = tr("The account is not available.");
    } else {
        // a folder added meanwhile had no final sync
        const auto accountFolders = foldersForAccount(accountId);
        if (QSet<Folder *>(accountFolders.cbegin(), accountFolders.cend()) != QSet<Folder *>(pending->finalSyncs.keyBegin(), pending->finalSyncs.keyEnd())) {
            result.error = tr("The account was not switched to virtual files, nothing changed. Its folders changed meanwhile.");
        } else {
            QStringList localOnly;
            for (const auto &s : std::as_const(pending->finalSyncs)) {
                for (const auto &path : s.localOnly) {
                    localOnly.append(QDir::toNativeSeparators(path));
                }
            }
            result = switchAccountToFileProvider(pending->accountState);
            if (result.error.isEmpty()) {
                localOnly.sort();
                result.localOnlyFileCount = localOnly.size();
                result.localOnlyFiles = localOnly.mid(0, maxListedLocalOnlyFiles);
            }
        }
    }
    // never from within a sync signal: the caller may open a modal dialog, which would stall the scheduler
    QTimer::singleShot(0, this, [done = std::move(pending->done), result] { done(result); });
}

FolderMan::VirtualFilesSwitchResult FolderMan::switchAccountToFileProvider(AccountState *accountState)
{
    const QUuid accountId = accountState->account()->uuid();
    if (virtualFilesSwitch(accountId) != VirtualFilesSwitch::ToFileProvider) {
        return {tr("Virtual files are not available for this account."), {}, {}, {}, 0};
    }
    const QString blocker = switchToFileProviderBlocker(accountId);
    if (!blocker.isEmpty()) {
        return {blocker, {}, {}, {}, 0};
    }

    qCInfo(lcFolderMan) << "Switching account" << accountId << "to the File Provider";
    VirtualFilesSwitchResult result;
    for (Folder *f : foldersForAccount(accountId)) {
        result.unsyncedLocalPaths.append(QDir::toNativeSeparators(f->cleanPath()));
        // keeps the local files, removes the journal
        removeFolderFromGui(f);
    }
    setAccountUsesFileProvider(accountState, true);
    // nothing is downloaded: every space gets a folder
    loadSpacesAndCreateFolders(accountState, true);
    QSet<QString> allSpaceIds;
    for (auto *space : accountState->account()->spacesManager()->spaces()) {
        allSpaceIds.insert(space->id());
    }
    result.failedSpaces = settleUnsyncedSpacesAfterSwitch(accountState, allSpaceIds);
    return result;
}

FolderMan::VirtualFilesSwitchResult FolderMan::switchAccountToClassic(AccountState *accountState)
{
    if (!accountState || !accountState->account() || !accountState->account()->spacesManager()) {
        return {tr("The account is not available."), {}, {}, {}, 0};
    }
    Account *account = accountState->account();
    const QUuid accountId = account->uuid();
    if (virtualFilesSwitch(accountId) != VirtualFilesSwitch::ToClassic) {
        return {tr("The account does not use virtual files."), {}, {}, {}, 0};
    }
    const QString blocker = switchToClassicBlocker(accountId);
    if (!blocker.isEmpty()) {
        return {blocker, {}, {}, {}, 0};
    }
    if (!account->spacesManager()->isReady()) {
        return {tr("The account's %1 are not known yet. Try again once the account is connected.").arg(CommonStrings::spaces()), {}, {}, {}, 0};
    }

    // the classic folders go below the account's sync root, which a File Provider account may never have had
    if (!account->hasDefaultSyncRoot()) {
        const QString syncRoot = suggestSyncFolder(NewFolderType::SpacesSyncRoot, accountId);
        if (!FolderManagementUtils::prepareFolder(syncRoot)) {
            return {tr("The folder %1 could not be created.").arg(QDir::toNativeSeparators(syncRoot)), {}, {}, {}, 0};
        }
        qCInfo(lcFolderMan) << "Account" << accountId << "gets the sync root" << syncRoot;
        account->setDefaultSyncRoot(syncRoot);
        Utility::markDirectoryAsSyncRoot(syncRoot, accountId);
        AccountManager::instance()->saveAccount(account);
    } else if (!FolderManagementUtils::prepareFolder(account->defaultSyncRoot())) {
        return {tr("The folder %1 could not be created.").arg(QDir::toNativeSeparators(account->defaultSyncRoot())), {}, {}, {}, 0};
    }

    qCInfo(lcFolderMan) << "Switching account" << accountId << "from the File Provider to classic folders";
    // only the spaces the user synced get a classic folder (they download everything): the others stay unsynced
    QSet<QString> syncedSpaceIds;
    for (Folder *f : foldersForAccount(accountId)) {
        syncedSpaceIds.insert(f->spaceId());
        // the last one removes the domain, unsynced edits are preserved by the system
        removeFolderFromGui(f);
    }

    setAccountUsesFileProvider(accountState, false);
    loadSpacesAndCreateFolders(accountState, false, syncedSpaceIds);

    VirtualFilesSwitchResult result;
    result.failedSpaces = settleUnsyncedSpacesAfterSwitch(accountState, syncedSpaceIds);
    return result;
}

QStringList FolderMan::settleUnsyncedSpacesAfterSwitch(AccountState *accountState, const QSet<QString> &expectedSpaceIds)
{
    GraphApi::SpacesManager *spacesMgr = accountState->account()->spacesManager();
    const QUuid accountId = accountState->account()->uuid();

    QStringList failed;
    auto &unsynced = _unsyncedSpaces[accountId];
    for (auto *space : spacesMgr->spaces()) {
        if (folder(accountId, space->id())) {
            unsynced.remove(space->id());
            continue;
        }
        unsynced.insert(space->id(), space);
        if (expectedSpaceIds.contains(space->id())) {
            qCWarning(lcFolderMan) << "Switching virtual files: no folder could be added for space" << space->displayName();
            failed.append(space->displayName());
        }
    }
    emit unsyncedSpaceCountChanged(accountId, unsynced.count(), spacesMgr->spacesCount());
    return failed;
}

void FolderMan::resumeInterruptedFileProviderRemovals()
{
    if (!VfsPluginManager::instance().isVfsPluginAvailable(Vfs::MacFileProvider)) {
        return;
    }
    for (AccountState *accountState : AccountManager::instance()->accounts()) {
        if (!accountState->account()) {
            continue;
        }
        const QUuid accountId = accountState->account()->uuid();
        const auto folders = foldersForAccount(accountId);
        if (std::any_of(folders.cbegin(), folders.cend(), [](Folder *f) { return f->definition().virtualFilesMode() == Vfs::MacFileProvider; })) {
            continue;
        }
        // a File Provider definition this launch couldn't load still has its Space in the domain: removing the domain for the
        // interrupted removals would take that Space with it. Its folder finishes them once it loads.
        if (!_keptFileProviderSpaces.value(accountId).isEmpty()) {
            qCInfo(lcFolderMan) << "Not finishing the interrupted File Provider removals of account" << accountId
                                << ": it has File Provider folders that could not be loaded";
            continue;
        }
        // cheap when there is nothing to finish; the work goes on without the instance
        std::unique_ptr<Vfs> vfs(VfsPluginManager::instance().createVfsFromPlugin(Vfs::MacFileProvider, nullptr));
        if (vfs) {
            vfs->resumeInterruptedRemovals(accountState->account());
        }
    }
}

QList<FileProviderPreservedData::Entry> FolderMan::preservedUserData(const QUuid &accountId) const
{
    auto settings = ConfigFile::makeQSettings();
    return FileProviderPreservedData::list(settings, accountId);
}

QList<QUuid> FolderMan::accountsWithPreservedUserData() const
{
    auto settings = ConfigFile::makeQSettings();
    settings.beginGroup(QStringLiteral("FileProvider"));
    const QStringList groups = settings.childGroups();
    settings.endGroup();
    QList<QUuid> accountIds;
    for (const QString &group : groups) {
        const QUuid accountId = QUuid::fromString(group);
        if (!accountId.isNull() && !FileProviderPreservedData::list(settings, accountId).isEmpty()) {
            accountIds.append(accountId);
        }
    }
    return accountIds;
}

void FolderMan::dismissPreservedUserData(const QUuid &accountId, const QString &path)
{
    qCInfo(lcFolderMan) << "The user dismissed the files of account" << accountId << "the system kept at" << path;
    auto settings = ConfigFile::makeQSettings();
    FileProviderPreservedData::dismiss(settings, accountId, path);
}

Folder *FolderMan::addFolderFromScratch(AccountState *accountState, FolderDefinition &&folderDefinition, bool useVfs)
{
    // the mode is decided first: it decides the local path
    if (useVfs) {
        folderDefinition.setVirtualFilesMode(VfsPluginManager::instance().preferredVfsModeForNewFolders());
    }

    if (folderDefinition.virtualFilesMode() == Vfs::MacFileProvider) {
        if (!accountState || !accountState->account()) {
            return nullptr;
        }
        // the files live in the File Provider domain, the local path is a private stub holding the idle journal
        const QString stubPath = FolderManagementUtils::fileProviderStubPath(accountState->account()->uuid(), folderDefinition.id());
        if (!FolderManagementUtils::isFileProviderStubPath(stubPath, accountState->account()->uuid(), folderDefinition.id())
            || !FolderManagementUtils::prepareFolder(stubPath)) {
            return nullptr;
        }
        // set once the directory exists, so the canonical path is resolved
        folderDefinition.setLocalPath(stubPath);
    } else if (!FolderManagementUtils::prepareFolder(folderDefinition.localPath())) {
        return nullptr;
    }

    folderDefinition.setJournalPath(SyncJournalDb::makeDbName(folderDefinition.localPath()));

    // this is here because allegedly, old clients may not remove the old journal when the sync is removed.
    // This is currently done in wipeForRemoval
    if (!ensureJournalGone(folderDefinition.absoluteJournalPath())) {
        return nullptr;
    }

    auto newFolder = addFolder(accountState, folderDefinition);

    // a File Provider stub that no folder uses (this one failed, or the space already had a folder) is not left behind
    if (folderDefinition.virtualFilesMode() == Vfs::MacFileProvider && (!newFolder || newFolder->id() != folderDefinition.id())
        && FolderManagementUtils::isFileProviderStubPath(folderDefinition.localPath(), accountState->account()->uuid(), folderDefinition.id())) {
        qCInfo(lcFolderMan) << "Removing the unused File Provider stub" << folderDefinition.localPath();
        QDir(folderDefinition.localPath()).removeRecursively();
    }

    if (newFolder) {
        // no favorite link to the stub of a folder whose vfs doesn't use the sync engine
        if (newFolder->vfs().mode() != Vfs::WindowsCfApi && newFolder->vfs().usesSyncEngine()) {
            Utility::setupFavLink(folderDefinition.localPath());
        }
        qCDebug(lcFolderMan) << "Local sync folder" << folderDefinition.localPath() << "successfully created";
    } else {
        qCWarning(lcFolderMan) << "Failed to create local sync folder: " << folderDefinition.localPath();
    }

    // we should not emit any folder list change from this function because it can be called in bulk as well as individual operations
    return newFolder;
}

// todo: #1
void FolderMan::addFolderFromGui(AccountState *accountState, const SyncConnectionDescription &description)
{
    if (!accountState || !accountState->account())
        return;

    // no mixed accounts: every folder of a File Provider account is a File Provider folder, or there is none
    if (accountUsesFileProvider(accountState->account()->uuid())
        && !(description.useVirtualFiles && VfsPluginManager::instance().preferredVfsModeForNewFolders() == Vfs::MacFileProvider)) {
        qCWarning(lcFolderMan) << "Not adding a folder for space" << description.displayName
                               << ": the account's folders use the File Provider, the new one would not";
        return;
    }

    setSyncEnabled(false);

    FolderDefinition definition(description.davUrl, description.spaceId, description.displayName);
    definition.setLocalPath(description.localPath);
    definition.setTargetPath(description.remotePath);
    definition.setPriority(description.sortPriority);
    auto f = addFolderFromScratch(accountState, std::move(definition), description.useVirtualFiles);


    if (f) {
        QUuid accountId = accountState->account()->uuid();
        saveFolder(f);
        emit folderAdded(accountId, f);

        if (_unsyncedSpaces.contains(accountId) && _unsyncedSpaces[accountId].contains(f->spaceId()))
        {
            _unsyncedSpaces[accountId].remove(f->spaceId());
            emit unsyncedSpaceCountChanged(accountId, _unsyncedSpaces[accountId].count(), accountState->account()->spacesManager()->spacesCount());
        }

        // a folder whose vfs doesn't use the sync engine never syncs: no selective sync list in its idle journal, nothing to schedule
        if (f->vfs().usesSyncEngine()) {
            f->updateSelectiveSyncExclusions(description.selectiveSyncBlackList);
            _scheduler->enqueueFolder(f, SyncScheduler::Priority::High);
        }
    }
    setSyncEnabled(true);
}

QString FolderMan::suggestSyncFolder(NewFolderType folderType, const QUuid &accountUuid)
{
    return FolderMan::instance()->findGoodPathForNewSyncFolder(QDir::homePath(), Theme::instance()->appName(), folderType, accountUuid);
}



std::unique_ptr<FolderMan> FolderMan::createInstance()
{
    OC_ASSERT(!_instance);
    _instance = new FolderMan();
    return std::unique_ptr<FolderMan>(_instance);
}

} // namespace OCC
