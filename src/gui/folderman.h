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


#pragma once

#include "gui/owncloudguilib.h"

#include "common/fileproviderpreserveddata.h"
#include "folder.h"
#include "scheduling/syncscheduler.h"

#include <QList>
#include <QObject>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

namespace OCC {

class FolderMan;
namespace TestUtils {
    // prototype for test friend
    FolderMan *folderMan();
}

class Application;
class SyncResult;
class SocketApi;
class LockWatcher;

/**
 * @brief Return object for Folder::trayOverallStatus.
 * @ingroup gui
 */
class TrayOverallStatusResult
{
public:
    QDateTime lastSyncDone;

    void addResult(Folder *f);
    const SyncResult &overallStatus() const;

private:
    SyncResult _overallStatus;
};


/**
 * @brief The FolderMan class
 * @ingroup gui
 *
 * The FolderMan knows about all loaded folders and is responsible for
 * scheduling them when necessary.
 *
 * A folder is scheduled if:
 * - The configured force-sync-interval has expired
 *   (_timeScheduler and slotScheduleFolderByTime())
 *
 * - A folder watcher receives a notification about a file change
 *   (_folderWatchers and Folder::slotWatchedPathsChanged())
 *
 * - The folder etag on the server has changed
 *   (_etagPollTimer)
 *
 * - The locks of a monitored file are released
 *   (_lockWatcher and slotWatchedFileUnlocked())
 *
 * - There was a sync error or a follow-up sync is requested
 *   (_timeScheduler and slotScheduleFolderByTime()
 *    and Folder::slotSyncFinished())
 */
class OWNCLOUDGUI_EXPORT FolderMan : public QObject
{
    Q_OBJECT
public:
    /**
     * For a new folder, the type guides what kind of checks are done to ensure the new folder is not embedded in an existing one.
     * Or in case of a space folder, that if the new folder is in a Space sync root, it is the sync root of the same account.
     */
    enum class NewFolderType {
        SpacesSyncRoot,
        SpacesFolder,
    };

    // Refactoring todo: why does this duplicate most of the folder definition?
    struct SyncConnectionDescription
    {
        /***
-         * The WebDAV URL for the sync connection.
         */
        QUrl davUrl;

        /***
         * The id of the space or empty in case of ownCloud 10.
         */
        QString spaceId;

        /***
         * The local folder used for the sync.
         */
        QString localPath;

        /***
         * The relative remote path
         */
        QString remotePath;

        /***
         * The Space name to display in the list of folders or an empty string.
         */
        QString displayName;

        /***
         * Wether to use virtual files.
         */
        bool useVirtualFiles;

        uint32_t sortPriority;

        QSet<QString> selectiveSyncBlackList;
    };

    static QString suggestSyncFolder(NewFolderType folderType, const QUuid &accountUuid);

    /**
     * @brief Check a path for a new spaces sync root or spaces folder for validity.
     *
     * @param path The path to check
     * @param folderType The kind of folder that is to be created (Folder or Spaces sync root)
     * @param the account UUID for the which the folder is created
     * @return an error string if there is a problem, or an null string if the path is valid
     *
     * Checks:
     *  - spaces sync root not in a syncdb folder (a space folder)
     *  - spaces sync root not in another spaces sync root
     *  - space folder not in a syncdb folder (another space folder)
     *  - space folder *can* be in sync root, if:
     *  - space folder not in a spaces sync root of other account (check with account uuid) or (possibly branded) client
     */
    QString checkPathValidity(const QString &path, NewFolderType folderType, const QUuid &accountUuid) const;

    static std::unique_ptr<FolderMan> createInstance();

    ~FolderMan() override;

    /**
     * Helper to access the FolderMan instance
     * Warning: may be null in unit tests
     */
    // TODO: eliminate FolderMan as globally available resource.
    static FolderMan *instance();

    /**
     *  loads all folders from the config into the manager.
     *
     *  returns empty if a downgrade of a folder was detected
     *  otherwise it will return the number of folders that were set up (this can be zero when no folders were previously configured).
     *
     *  emits folderListChanged
     */
    std::optional<qsizetype> setupFoldersFromConfig();

    /**
     *
     *  Extremely important refactoring todo: addFolder should not be public!
     *  It is currently "required" for some tests which is not really cool, as it does not represent a complete/standalone impl.
     *
     *  core step in any add folder routine. it validates the definition, instantiates vfs, instantiates the folder and validates whether
     *  it had setup errors.
     *
     *  it is up to the caller to create the local sync folder (corresponding to the local path in the def) using the new FolderManagementUtils::prepareFolder,
     *  connect the folder, save it to settings, etc.
     *
     */
    Folder *addFolder(AccountState *accountState, const FolderDefinition &folderDefinition);


    /**
     *  sets up sync folders/spaces after adding a new account via the gui
     */
    void setUpInitialSyncFolders(AccountState *accountState, bool useVfs);

    void setUpInitialSpaces(AccountState *accountState);


    // Refactoring todo: this function actually just returns the internal vector of folders. I do not see any evidence of
    // what is docced here, at least related to this specific function.
    // Propose changing the container to a hash or similar anyway to allow fast retrieval of folder by id and other
    // maintenance activities.
    /** Find folder setting keys that need to be ignored or deleted for being too new.
     *
     * The client has a maximum supported version for the folders lists (maxFoldersVersion
     * in folderman.cpp) and a second maximum version for the contained folder configuration
     * (FolderDefinition::maxSettingsVersion()). If a future client creates configurations
     * with higher versions the older client will not be able to process them.
     *
     * Skipping or deleting these keys prevents accidents when switching from a newer
     * client to an older one.
     *
     * This function scans through the settings and finds too-new entries that can be
     * ignored (ignoreKeys) and entries that have to be deleted to keep going (deleteKeys).
     *
     * This data is used in Application::configVersionMigration() to backward-migrate
     * future configurations (possibly with user confirmation for deletions) and in
     * FolderMan::setupFolders() to know which too-new folder configurations to skip.
     */
    QList<Folder *> folders() const;

    QList<Folder *> foldersForAccount(const QUuid &accountId);

    /**
     * Whether the account's folders use the macOS File Provider: then every new folder of the account does, too (no mixed accounts).
     *
     * Persisted per account as Accounts/<groupIndex>/virtualFilesMode, so it outlives the account's last folder and goes with
     * the account. An account from before that key counts as using it when it has a loaded or kept File Provider folder; the key
     * is written then.
     */
    bool accountUsesFileProvider(const QUuid &accountId) const;

    /// Persists the account's choice, see accountUsesFileProvider(). Without it the account is a classic one.
    void setAccountUsesFileProvider(AccountState *accountState, bool uses);

    /// The account's "virtual files" switch, see switchAccountToFileProviderAfterFinalSync() and switchAccountToClassic()
    enum class VirtualFilesSwitch {
        /// not offered: the account is a classic one and the macOS File Provider is not available
        None,
        /// "Use virtual files for this account": a classic account, and the File Provider is available
        ToFileProvider,
        /// "Stop using virtual files": the account uses the File Provider, offered even when this build can't load it
        /// (switchToClassicBlocker() says why it can't be done then)
        ToClassic
    };
    VirtualFilesSwitch virtualFilesSwitch(const QUuid &accountId) const;

    /**
     * Why the account can't start switching to the File Provider now, empty if it can: the account must be ready to sync and
     * every folder able to sync (not paused, available, started), since the switch first synchronizes each of them.
     */
    QString switchToFileProviderBlocker(const QUuid &accountId) const;

    /**
     * Why the account can't switch back to classic folders, empty if it can: this build must load the File Provider and every
     * File Provider folder of the account must be loaded, or their domain, store and stubs would be left behind.
     */
    QString switchToClassicBlocker(const QUuid &accountId) const;

    struct VirtualFilesSwitchResult
    {
        /// set when the switch was refused or stopped: then nothing changed
        QString error;
        /// classic -> File Provider: the local folders of the removed classic folders, whose files stay where they are, unsynced
        QStringList unsyncedLocalPaths;
        /// display names of the spaces that should have got a folder in the new mode but didn't: they are offered as unsynced spaces
        QStringList failedSpaces;
        /// classic -> File Provider: the ignored files and conflict copies the final syncs reported, which were never uploaded and
        /// exist only in the unsynced copies (the first maxListedLocalOnlyFiles of them, native separators) and their number.
        /// Silently excluded files, such as hidden ones, are not reported by a sync.
        QStringList localOnlyFiles;
        qsizetype localOnlyFileCount = 0;
    };
    static constexpr qsizetype maxListedLocalOnlyFiles = 20;

    /**
     * Switches a classic account to the File Provider, without losing local changes.
     *
     * Refused for switchToFileProviderBlocker(). Otherwise every folder of the account gets a final sync with a full local
     * discovery. A sync of the folder that starts again right after it (eg for changes seen when it started, or a follow-up the
     * engine asked for) is part of it. Each folder's last sync must end without errors (ignored files and conflict copies are
     * allowed and reported), need no follow-up and have looked at every local file (else one more is run). Then, when no folder reported a changed file or started syncing again for fileProviderSwitchQuietPeriod, the
     * changes the folder watchers still batch are flushed: none may be real. Only then is the account switched; otherwise, or when a
     * folder can't sync any more, syncs more than maxFinalSyncRuns times, or none of its final syncs gets going for
     * fileProviderSwitchStallTimeout, the switch is stopped and nothing changes.
     *
     * The switch removes each classic folder, keeping its files on disk, marks the account as a File Provider account and adds a
     * File Provider folder for each of its spaces through the initial-folder path.
     *
     * done is called exactly once, from the event loop (never from within a sync signal), unless FolderMan shuts down first.
     */
    void switchAccountToFileProviderAfterFinalSync(AccountState *accountState, std::function<void(const VirtualFilesSwitchResult &)> done);

    /// Whether switchAccountToFileProviderAfterFinalSync() is waiting for the account's final syncs
    bool isSwitchingToFileProvider(const QUuid &accountId) const;

    /// Stops a switch that is waiting for the final syncs: its done callback gets an error, nothing changes
    void cancelSwitchToFileProvider(const QUuid &accountId);

    /// How long the folders must stay quiet after their final syncs before the switch to the File Provider is done
    static std::chrono::milliseconds fileProviderSwitchQuietPeriod;
    /// How long the switch to the File Provider waits for a final sync to start while none is running
    static std::chrono::milliseconds fileProviderSwitchStallTimeout;
    /// How often a folder may sync during the switch to the File Provider before it counts as changing all the time
    static constexpr int maxFinalSyncRuns = 20;

    /**
     * Switches a File Provider account back to classic folders. Refused for switchToClassicBlocker().
     *
     * Removes every File Provider folder (the plugin removes the domain with the last one, the system preserves unsynced edits),
     * unmarks the account and adds a classic folder for each space that had a File Provider folder, under the account's default
     * sync root, through the initial-folder path. An account without a sync root gets the suggested one. Spaces the user didn't
     * sync stay unsynced.
     */
    VirtualFilesSwitchResult switchAccountToClassic(AccountState *accountState);

    /**
     * Where removals of the account's File Provider data (a folder's or the account's removal, a switch to classic folders) had
     * the system keep the user's unsynced files, oldest first (OCC::FileProviderPreservedData), until the user dismisses them.
     * Kept for an account that is gone, too; preservedUserDataChanged() announces changes.
     */
    QList<FileProviderPreservedData::Entry> preservedUserData(const QUuid &accountId) const;

    /// The accounts with preservedUserData(), also those that were removed since
    QList<QUuid> accountsWithPreservedUserData() const;

    /// The user has seen where the system kept the unsynced files at path: it is no longer in preservedUserData()
    void dismissPreservedUserData(const QUuid &accountId, const QString &path);

    /// Test seam: replaces AccountState::readyForSync() in switchToFileProviderBlocker(), null restores it
    void setAccountReadyForSyncCheckForTesting(std::function<bool(AccountState *)> check);


    /**
     * Returns the folder which the file or directory stored in path is in
     *
     * Optionally, the path relative to the found folder is returned in
     * relativePath.
     */
    Folder *folderForPath(const QString &path, QString *relativePath = nullptr) const;

    /**
     * Ensures that a given directory does not contain a sync journal file.
     *
     * @returns false if the journal could not be removed, true otherwise.
     */
    static bool ensureJournalGone(const QString &journalDbFile);
    static bool ensureFilesystemSupported(const FolderDefinition &folderDefinition);

    SocketApi *socketApi();

    /**
     * Attempts to find a non-existing, acceptable path for creating a new sync folder.
     *
     * Uses \a basePath as the baseline. It'll return this path if it's acceptable.
     *
     * Note that this can fail. If someone syncs ~ and \a basePath is ~/ownCloud, no
     * subfolder of ~ would be a good candidate. When that happens \a basePath
     * is returned.
     */
    QString findGoodPathForNewSyncFolder(const QString &basePath, const QString &newFolder, NewFolderType folderType, const QUuid &accountUuid) const;

    bool ignoreHiddenFiles() const;
    void setIgnoreHiddenFiles(bool ignore);

    bool moveToTrash() const;
    /// This slot will tell all sync engines to reload the sync options.
    void updateMoveToTrash(bool trashIt);

    /** Shut down routine
     *
     *  first disable syncs
     *
     *  emits folderListChanged to empty set
     *
     *  Then save and remove all folders.
     *
     *  Includes routine to abort any running sync and waits for the abort to finish, for safety.
     *
     */
    void shutdown();

    /**
     * If enabled is set to false, no new folders will start to sync.
     * The current one will finish.
     */
    void setSyncEnabled(bool);

    SyncScheduler *scheduler() { return _scheduler; }

    void setDirtyProxy();

    [[nodiscard]] bool isSpaceSynced(GraphApi::Space *space) const;

    /**
     * adds a folder from a gui operation. this is a "presetup" step that converts the SycnConnectionDescription to a FolderDefinition
     * and does a few other things uniquely required by the gui workflow.
     *
     * this handler also saves the new folder def that is created by user request
     *
     * emits folderAdded(newFolder)
     */
    // todo: #1
    // todo: #2
    void addFolderFromGui(AccountState *accountState, const SyncConnectionDescription &config);

    // todo: #3
    void removeFolderSettings(Folder *folder);

    /**
     * @brief folder retrieves the folder given the spaceId, or null if no folder exists for the account and space combo
     */
    Folder *folder(const QUuid &accountId, const QString &spaceId) const;

Q_SIGNALS:
    /**
      * signal to indicate a folder has changed its sync state.
      *
      * Attention: The folder may be zero. Do a general update of the state then.
      */
    void folderSyncStateChange(Folder *);

    /**
     * Emitted whenever the list of folders changes substantially.
     * this includes after building the list for a new account or restore from config
     * also when removing folders in bulk, on account removed or shutdown.
     */
    void folderListChanged(const QUuid &accountId, const QList<Folder *> folders);
    // emitted on incremental folder additions (eg when the user uses the folder wizard to create a new sync)
    void folderAdded(const QUuid &accountId, Folder *folder);
    // emitted on incremental folder removal (eg when the user deletes a sync connection via gui)
    void folderRemoved(const QUuid &accountId, Folder *folder);

    // still working these out but generally this belongs in folderman more than anywhere else as it can cross ref
    // existing folders and track unsynced spaces
    // still need to figure out how to "track" synced folder count when a space had a folder but was deleted
    // server side. we show these as "unavailable" in the folder list but really not sure how the effectively dead folder
    // is "counted"
    // void syncedSpaceCountChanged(QUuid accountId, int syncedCount);
    // void unsyncedSpacesChanged(QUuid accountId, QSet<GraphApi::Space *> unsyncedSpaces, int totalSpaceCount);
    void unsyncedSpaceCountChanged(QUuid accountId, int unsyncedCount, int totalSpaces);

    /// preservedUserData() of the account changed, maybe long after the removal that kept the files (its folders may be gone)
    void preservedUserDataChanged(const QUuid &accountId);

    /// Freeing up space in the folder (Vfs::setPinState() with OnlineOnly) could not remove count files, see Vfs::evictionsFailed()
    void evictionsFailed(OCC::Folder *folder, const QString &relFilePath, int count);

public Q_SLOTS:

    /**
     * Schedules folders of newly connected accounts, terminates and
     * de-schedules folders of disconnected accounts.
     */
    void slotIsConnectedChanged();

    /**
     * Triggers a sync run once the lock on the given file is removed.
     *
     * Automatically detemines the folder that's responsible for the file.
     * See slotWatchedFileUnlocked().
     */
    void slotSyncOnceFileUnlocks(const QString &path, FileSystem::LockMode mode);

    // emits folderRemoved
    void removeFolderFromGui(Folder *f);
    void forceFolderSync(Folder *f);

    // this was private which then required Application be a friend of FolderMan...
    // I am not sure why the Application seems to be the "master" minder of account manager signals
    // but I think this will soon change
    void slotServerVersionChanged(Account *account);

private Q_SLOTS:

    void slotFolderSyncPauseChanged(Folder *, bool paused);
    void slotFolderCanSyncChanged();
    void slotFolderSyncStarted();
    void slotFolderSyncFinished(const SyncResult &);

    void slotRemoveFoldersForAccount(AccountState *accountState);

    // saves folder using an internally created QSettings instance. This is used for "one off" persistence operations
    // that should be synced immediately - eg when the user adds a new folder sync from the gui or as slot to eg persist a property
    // change
    // see second version of saveFolder, below, for use when persisting many folders in a row
    void saveFolder(Folder *folder);


private:
    explicit FolderMan();

    /**
     * Adds a folder "from scratch" as oppossd to from config, which requires less setup than when you create the folder
     * from some dynamic operation (eg folders from new account or via the gui add folder sync operations).
     */
    Folder *addFolderFromScratch(AccountState *accountState, FolderDefinition &&definition, bool useVfs);

    /**
     *  private handler connected to spacesManager::ready signal
     *  this is a bit weird as you have to ask the manager if it's ready then wait for the signal before actually loading
     *  the spaces. this function loads all the spaces into folders in the FolderMan and saves them in an efficient manner
     *
     *  emits folderListChanged
     *
     *  onlySpaceIds limits the folders to those spaces
     */
    void loadSpacesAndCreateFolders(AccountState *accountState, bool useVfs, const std::optional<QSet<QString>> &onlySpaceIds = {});

    /**
     *  similar to loadSpacesAndCreateFolders but it skips the folder creation and basically just calls onSpacesAdded to ensure the
     *  current spaces are known to the folderman when account is created using selective sync instead of sync all or use vfs
     */
    void loadSpacesAlone(AccountState *accountState);

    /**
     * @brief onSpacesAdded - handles notice from spaces manager that spaces were added
     * @param accountId - account the new spaces live in
     * @param spaces - the new spaces
     * @param totalSpaceCount - total space count after new spaces added
     *
     * important change: the spaces manager now filters out disabled spaces automatically so no one else should be trying to figure out
     * if a space is disabled or not - they will not be part of the active space set from now on
     */
    void onSpacesAdded(const QUuid &accountId, QList<GraphApi::Space *> spaces, int totalSpaceCount);

    /**
     * @brief onSpacesRemoved - handles notice from spaces manager that spaces were removed
     * @param accountId - account the spaces lived in
     * @param spaceIds - these are the spoace id's of removed spaces since the pointers are already gone
     * @param totalSpaceCount - the number of spaces available after removal
     *
     * important change: spaces that have been disabled will now appear in the "removed" collection because the spaces manager filters
     * them out from the start, now.
     */
    void onSpacesRemoved(const QUuid &accountId, QList<QString> spaceIds, int totalSpaceCount);

    /**
     *  reads the folder defs from the config for a single account.
     *  it is important to use a preconfigured settings instance here instead of using a series of one-off instances, to improve efficiecy
     *  by reducing file operations when loading many folders.
     *
     *  The settings should be configured to group "Accounts" before it's passed to this function.
     *
     *  returns false when a downgrade of the database is detected, true otherwise.
     */
    bool addFoldersFromConfigByAccount(QSettings &settings, AccountState *account);

    // tests folder def for minimum reqs
    bool validateFolderDefinition(const FolderDefinition &folderDefinition);

    /** Connects a folder instance, provided it has no setup errors
     */
    void connectFolder(Folder *folder);

    /* disconnects a folder instance, provided it has no setup errors
     */
    void disconnectFolder(Folder *folder);

    /* disconnects the signals that trigger autosave
     * this is a bit dirty imo but we need to disconnect the autosave handling when a folder is removed from the settings
     * because in the subsequent step where the folder is removed from the folder man, we will get a stray signal or two that causes it
     * to be written back to the config again.
     * we can't call removeFromSettings after removeFolderSync as the folder is deleted in that step
     * in future when we have a better encapsulation on the folder manager this small detail will be easier to manage.
     */
    void disconnectAutoSave(Folder *folder);

    /* saves folder using the given instance of config settings already set to group "Accounts"
     * The main purpose of this version is to allow using a single settings instance to persist multiple folders
     * in a row before syncing -> we save a lot of expensive file operations this way
     */
    void saveFolder(Folder *folder, QSettings &settings);

    // used to reduce file operation overhead when removing multiple folders
    // note: the settings need to be set to the group = accounts/accountIdAlias (alias provided by Account::groupIndex())
    void removeFolderSettings(const QByteArray &folderId, QSettings &settings);

    /**
     *  Removes a folder sync permanently and deletes the folder
     *  Not for general folder cleanup
     *  it is caller's responsibility to remove folder from settings if necessary.
     */
    void deleteFolderSync(Folder *);

    /** Queues all folders for syncing. */
    void scheduleAllFolders();

    /// Whether the space has a File Provider folder definition that is kept in the settings but could not be loaded.
    /// Such a space must not get another folder, nor be offered as unsynced.
    bool hasKeptFileProviderDefinition(const QUuid &accountId, const QString &spaceId) const;

    /// The switch itself, once the final syncs of switchAccountToFileProviderAfterFinalSync() are done
    VirtualFilesSwitchResult switchAccountToFileProvider(AccountState *accountState);

    /// Ends a pending switch to the File Provider: switches when abortReason is empty, else reports it. Calls its done callback.
    void finishSwitchToFileProvider(const QUuid &accountId, const QString &abortReason);

    /// At startup: for each account without a File Provider folder, loaded or kept (hasKeptFileProviderDefinition()), finishes
    /// the removals of its File Provider data a quit interrupted (Vfs::resumeInterruptedRemovals()); a File Provider folder
    /// finishes them itself
    void resumeInterruptedFileProviderRemovals();

    bool isAccountReadyForSync(AccountState *accountState) const;

    /// Why the folder can't run a final sync before a switch to the File Provider, empty if it can
    QString finalSyncBlocker(Folder *folder) const;

    /// After a virtual files switch added the account's folders: spaces with a folder are no longer unsynced, those without one
    /// are. Returns the display names of those that should have got one (expectedSpaceIds).
    QStringList settleUnsyncedSpacesAfterSwitch(AccountState *accountState, const QSet<QString> &expectedSpaceIds);

    // finds all folder configuration files
    // and create the folders
    QString getBackupName(QString fullPathName) const;

    // makes the folder known to the socket api
    // pair this with _socketApi->slotUnregisterPath(folder);
    void registerFolderWithSocketApi(Folder *folder);

    void scheduleFoldersForAccount(const QUuid &accountId);

    // Helper for `checkPathValidity`. It first checks if the folder `path` exists, and if not recusively checks its parent. When a folder
    // is found, it checks for sync root markers. See the documentation of `checkPathValidity` for when a path is valid. If the path
    // is valid, a null-string is returned. When a path is invalid, an error string is returned.
    //
    // For example: start with /x/y/z
    // First check is if z exists. If not, retry with /x/y.
    // Now if /x/y exists, check for markers wether this is used as a spaces folder, or a sync root for another account. If it is, return an error message. If
    // not, check /x. When a path is valid, the null string is returned.
    static QString findExistingFolderAndCheckValidity(const QString &path, NewFolderType folderType, const QUuid &accountUuid);

    QString _folderConfigPath;
    bool _ignoreHiddenFiles = true;
    bool _moveToTrash = false;

    /// Folder aliases from the settings that weren't read
    QSet<QString> _additionalBlockedFolderAliases;

    /// Watches files that couldn't be synced due to locks
    QScopedPointer<LockWatcher> _lockWatcher;

    /// Scheduled folders that should be synced as soon as possible
    SyncScheduler *_scheduler;

    std::unique_ptr<SocketApi> _socketApi;

    mutable QMap<QString, Result<void, QString>> _unsupportedConfigurationError;

    static FolderMan *_instance;

    // the inner hash contains the folder pointers hashed against their spaceId which makes any kind if retrieval *much*
    // faster. the folders need to be split by account id for a variety of reasons, but a very important factor is that the "shares" space
    // always has the same space id even across accounts.
    // uuid is the account id, qstring is the folder's space id, folder is obvious I hope
    QHash<QUuid, QHash<QString, Folder *>> _folders;


    // similar to the _folders container, unsynced spaces need to be split by account id primarily because the "shares" space
    // always has the same space id even across accounts.
    // inner hash contains the unsynced spaces hashed by spaceid
    // uuid is the account id, qstring is the space id, space is self explanatory
    QHash<QUuid, QHash<QString, GraphApi::Space *>> _unsyncedSpaces;

    // File Provider folder definitions kept in the settings although addFolder failed (eg the plugin is missing):
    // account id -> space ids. Cleared with the account's folders and on shutdown.
    QHash<QUuid, QSet<QString>> _keptFileProviderSpaces;

    // switches to the File Provider waiting for their final syncs, by account id
    struct PendingFileProviderSwitch;
    QHash<QUuid, std::shared_ptr<PendingFileProviderSwitch>> _pendingFileProviderSwitches;

    std::function<bool(AccountState *)> _accountReadyForSyncCheck;

    // as far as I can tell these are paused folders, not to be confused with folders whose space is disabled. We add and remove folders to this
    // set when they are paused/resumed but aside from that we don't really do anything with it.
    QSet<Folder *> _disabledFolders;

    // the literal is needed to get the tests to build
    inline static const QString IgnoreHiddenFilesKey = QStringLiteral("ignoreHiddenFiles");
    inline static const QString MoveToTrashKey = QStringLiteral("moveToTrash");
};

} // namespace OCC
