# Sync engine, journal, folder lifecycle and GUI: how they use VFS (for an Apple File Provider port)

**Repo:** master at `a0eb60333`. Read-only exploration; paths are relative to the repository root.

**Bottom line.** The sync engine, folder lifecycle, journal and GUI all assume one thing: the main app owns a normal POSIX sync folder and drives the OS. It scans it with `readdir`/`lstat`, writes placeholders and downloads into it, and keeps its own SQLite database inside it. Apple File Provider reverses that: the OS owns the folder and calls an extension. So on macOS the engine's local half cannot be pointed at a CloudStorage folder. The extension has to become its local side.

**Corrections to the brief.** `src/gui/accountsettings.cpp`, `src/gui/newwizard` and any `AccountConfiguredSetupWizardState` do not exist on master. Their current equivalents are `src/gui/newaccountwizard/*`, `src/gui/folderwizard/*`, `src/gui/FoldersGui/accountfolderscontroller.cpp` and `src/gui/accountsgui/*`. The pinned/unpinned attribute logic lives in the Windows plugin (`src/plugins/vfs/win/vfs_win.cpp:1005-1026`), which I touched only where it shows the engine's contract.

---

## 1. Sync engine: how virtual files flow

### Item types

From `src/csync/csync.h:120-147`:

- `ItemTypeVirtualFile = 4`: a dehydrated placeholder.
- `ItemTypeVirtualFileDownload = 5`: a hydration request.
- `ItemTypeVirtualFileDehydration`: a dehydration request.
- The comment says the plugin's local scan can report types 5 and dehydration directly, for example from OS pin attributes. The Windows plugin does this from the `FILE_ATTRIBUTE_PINNED`/`UNPINNED` attributes (`vfs_win.cpp:1010-1023`). The Off plugin's `statTypeVirtualFile` does nothing (`src/plugins/vfs/off`).

### Setup

- `SyncOptions` holds a `QPointer<Vfs>` owned by the Folder (`src/libsync/syncoptions.h:38-59`).
- `SyncEngine` starts the root `ProcessDirectoryJob` with `PinState::AlwaysLocal` (`src/libsync/syncengine.cpp:415`).
- Each folder's pin state comes from `vfs->pinState(_currentFolder._local)` (`src/libsync/discovery.cpp:1426-1438`). A code comment there flags confusion over which path is used.

### Local scan

`DiscoverySingleLocalDirectoryJob::run` (`src/libsync/discoveryphase.cpp:185-250`):

- It runs `csync_vio_local_opendir`/`readdir` on a thread pool.
- `csync_vio_local_readdir` calls `lstat`, then `vfs->statTypeVirtualFile(file_stat, nullptr)` to override the type (`src/csync/vio/csync_vio_local_unix.cpp:103-113`). On Unix it passes `nullptr` where Windows passes `WIN32_FIND_DATA`.
- `csync_vio_local_stat` keeps only `UF_HIDDEN` from `st_flags` (`csync_vio_local_unix.cpp:143-147`). The `SF_DATALESS` flag macOS uses for files without local content is not captured.
- `LocalInfo.isVirtualFile` is set when the type is 4 or 5 (`discoveryphase.cpp:235`).

### Discovery decisions

All in `src/libsync/discovery.cpp`:

- **New remote file becomes a placeholder** if VFS is on and the pin is not AlwaysLocal: 433-440. The same rule applies when a remote directory turns into a file: 385-390.
- **Hydration request.** A DB or local type of `VirtualFileDownload` becomes SYNC/Down with type `VirtualFileDownload`: 392-399. There is a fallback for an unchanged server side at 301-314. DB tags are normalised back to plain types at 285-294.
- **Server change on a virtual file** is reduced to UPDATE_METADATA instead of a download: 675-686.
- **Dehydration.** A DB or local type of `VirtualFileDehydration` becomes SYNC/Down with that type: 710-719 and 752-755.
- `vfs->needsMetadataUpdate(*item)` triggers UPDATE_METADATA: 756.
- **Local virtual file with no DB entry** is deleted if `vfs->isDehydratedPlaceholder()`, otherwise ignored: 805-811 and 826-839.
- **Renames.** Virtual files skip the size/mtime check: 612-613. Local renames discard download/dehydrate tags: 938-942. Remote rename candidates are handled at 462-475 and 521-523.
- **Conflict involving a virtual file** forces `VirtualFileDownload`: 989-991.
- A re-created placeholder counts as a delete for move matching: 1084-1088 and `discoveryphase.cpp:99-117`.

### Propagation

**`PropagateDownloadFile::start`** (`src/libsync/propagatedownload.cpp:286-348`):

- Dehydration: checks the file hasn't changed and isn't locked, then `updateMetadata` (298-311).
- New placeholder: `vfs->createPlaceholder(*_item)` (327-347).
- With VFS off, virtual items are downgraded to plain files (313-316).

**Full download** writes a hidden temp file `.<name>.~<hex>` inside the sync folder (`propagatedownload.cpp:62-82`, 439). On finish (`downloadFinished`, ~780-850) it:

- calls `propagator()->updatePlaceholder(item, tmp, fn)`;
- checks the file hasn't changed since discovery;
- renames the temp file over the target with `FileSystem::uncheckedRenameReplace`;
- then calls `updateMetadata`.

**`OwncloudPropagator::updatePlaceholder` / `updateMetadata`** (`src/libsync/owncloudpropagator.cpp:807-845`):

- call `vfs->updateMetadata`, then `_journal->setFileRecord`;
- on `Locked`, set `_hasDirtyPlaceholder`, which is retried at the end of every sync (`syncengine.cpp:544-547`);
- directories are converted to placeholders on NEW/RENAME/UPDATE_METADATA (`owncloudpropagator.cpp:1114-1127`).

**Pin-state bookkeeping in propagation:**

- Local rename (`propagatorjobs.cpp:254-284`) and remote move (`propagateremotemove.cpp:135-165`) move the pin from the old path to the new one.
- Upload of a NEW file clears an inherited `OnlineOnly` pin (`propagateuploadcommon.cpp:383-390`).
- Remote move asserts it never sees download/dehydrate types (`propagateremotemove.cpp:73`).

**Direct filesystem operations.** Local mkdir, rename and delete use `FileSystem::mkpath`, `FileSystem::rename` and `QFile::moveToTrash`/`FileSystem::remove` directly on the sync folder (`propagatorjobs.cpp:118-130`, ~180, ~237).

**`src/libsync/syncfilestatustracker.cpp`** has no VFS logic. It reads the journal and the engine's state, and its `fileStatusChanged` reaches both `Vfs::onFileStatusChanged` (`src/gui/folder.cpp:466`) and `SocketApi::broadcastStatusPushMessage` (`src/gui/folderman.cpp:~819`).

### End-to-end today (Windows CfApi)

1. **Remote change noticed.** The spaces list refreshes every 30s (`src/libsync/graphapi/spacesmanager.cpp:32`). `ETagWatcher::slotSpaceChanged` (`src/gui/scheduling/etagwatcher.cpp:34`) sees a new etag and the folder is queued.
2. **Placeholder created.** Discovery marks the new file `ItemTypeVirtualFile`, and propagation calls `createPlaceholder` and writes the journal row with type 4.
3. **User opens the file.** The OS fetch callback calls the plugin, which fetches the bytes itself without running a sync. It finds the record with `journal->getFileRecordsByFileId` (`src/plugins/vfs/win/vfs_win.cpp:229`), then runs a `GETFileJob` (264-278). If something looks inconsistent it emits `needSync` (~321).
4. **Explicit "make available"** goes through a pin change and a sync instead: discovery sees type 5, `PropagateDownloadFile` downloads, and `updatePlaceholder` finishes.

**Dead code.** The DB-driven hydration request `Folder::implicitlyHydrateFile` (`src/gui/folder.cpp:601-629`) and `SyncJournalDb::markVirtualFileForDownloadRecursively` (`src/common/syncjournaldb.cpp:2056`) have **no callers**. They are leftovers from the old suffix-file VFS.

---

## 2. Journal database

### Location

- `makeDbName` puts `.sync_<infix>.db` **inside the sync folder** and test-creates a file there to prove it is writable (`src/common/syncjournaldb.cpp:110-132`).
- `FolderMan::addFolderFromScratch` stores it as a path relative to the folder (`folderman.cpp:1222`); `absoluteJournalPath()` is at `folder.h:100`.
- `-wal`, `-shm` and `-journal` files sit alongside and are marked hidden (`syncjournaldb.cpp:568-571`). `setFileHidden` does nothing on macOS (`filesystembase.cpp:90-109`).
- The `.sync_*`, `._sync_*` and `.owncloudsync.log` names are hard-excluded from sync (`src/csync/csync_exclude.cpp:154-166`).
- "Is this folder already in use?" is answered by counting `.sync_*.db` files in it (`src/gui/foldermanagement/foldermanagementutils.cpp:84-87`).

### Tables

- `metadata`, `downloadinfo`, `uploadinfo`, `blacklist`, `selectivesync`, `checksumtype`, `datafingerprint`, `flags`, `conflicts`, `version` (`syncjournaldb.cpp:331-460`, uploadinfo at 2293).
- **Per-item `metadata` row**: path hash, path, inode, modtime, type, etag (stored in a column called `md5`), fileid, remotePerm, filesize, ignoredChildrenRemote, contentChecksum and its type, hasDirtyPlaceholder (`syncjournaldb.cpp:331-352`, migrations 615-714). `SyncJournalFileRecord` mirrors these (`syncjournalfilerecord.h:52-62`).
- **Pin states** live in the `flags(path, pinState)` table (`syncjournaldb.cpp:439-445`), accessed through `PinStateInterface` (`syncjournaldb.h:319-401`).
  - The base `Vfs` default helpers (`setPinStateInDb` / `pinStateInDb` / `availabilityInDb`) store pins there, and availability combines `effectiveForPathRecursive` with `hasHydratedOrDehydratedFiles` (`src/common/vfs.cpp:101-139`, `syncjournaldb.cpp:1220-1240`).
  - Whether a plugin uses these defaults is up to the plugin: the Windows plugin derives pin types from file attributes (`vfs_win.cpp:1010-1023`).
- `downloadinfo` stores the temp-file path, which lives inside the sync folder.

### Assumptions that conflict with File Provider

- `PRAGMA locking_mode=EXCLUSIVE` by default, overridable with `OWNCLOUD_SQLITE_LOCKING_MODE` (`syncjournaldb.cpp:258-262`). **No other process can read the DB while the app has it open.** A sandboxed extension that needs fileid→path lookups (as Windows hydration does) cannot share it.
- The DB lives in the sync folder. Inside a File Provider folder it would be synced user content, and the sandboxed extension could not reach the app's copy anyway.
- `defaultJournalMode` turns off WAL only for paths under `/Volumes/` (`syncjournaldb.cpp:82-86`).
- `Folder::wipeForRemoval` deletes the DB and temp files straight from the folder (`folder.cpp:775-799`).
- The DB is not designed for two processes: `checkConnect` is called lazily from many threads under an in-process mutex.

---

## 3. Folder lifecycle, VFS choice, settings, spaces

### Model

One `Folder` per account × oCIS Space, stored as `FolderMan::_folders[accountUuid][spaceId]` (`folderman.cpp:786-788`, lookup 574-577). `FolderDefinition` holds the dav URL, spaceId, localPath, journalPath, targetPath, priority and `Vfs::Mode` (`src/gui/folder.h:54-155`).

### Building a folder

`FolderBuilder::buildFolder` (`src/gui/foldermanagement/folderbuilder.cpp:33-86`):

- opens the journal at `absoluteJournalPath`;
- creates the Vfs with `VfsPluginManager::createVfsFromPlugin(definition.virtualFilesMode())`;
- creates a `SyncEngine` on `canonicalPath()`.

The Folder constructor takes ownership and runs `startVfs` on the next event-loop turn (`folder.cpp:93-162`).

### `Folder::startVfs` (`folder.cpp:437-502`)

- `Vfs::pathSupportDetail` is a no-op outside Windows (`vfs.cpp:71-92`).
- It builds `VfsSetupParams` (filesystemPath, remotePath, journal, provider names and version, account, engine) and connects `SyncEngine::fileStatusChanged → Vfs::onFileStatusChanged`.
- On `started` it marks the `-wal`/`-shm` files excluded, applies sync options, calls `registerFolderWatcher()`, hooks `needSync` to a high-priority enqueue, and sets `_vfsIsReady`.
- On `error` it sets SetupError.

### Switching VFS on/off

`setVirtualFilesEnabled` → `changeVfsMode` (`folder.cpp:631-722`):

- It pauses the folder, saves and clears the selective-sync blacklist, and calls `wipeDehydratedVirtualFiles`. That deletes DB rows *and local placeholder files* via `FileSystem::remove` (`vfs.cpp:141-171`).
- It then stops, unregisters and replaces the Vfs, re-pins old blacklist entries as OnlineOnly, and restarts.
- The UI action exists only when `bestAvailableVfsMode()==WindowsCfApi` (`src/gui/FoldersGui/accountfolderscontroller.cpp:126-138, 159-193, 220-229`).

### Persistence

QSettings group `Accounts/<idx>/Folders/<uuid>` with keys localPath, journalPath, targetPath, spaceId, davUrl, displayName, paused, deployed, priority and `virtualFilesMode` (`folder.cpp:1135-1167`). `vfsModeChanged` triggers `saveFolder` (`folderman.cpp:815`).

### Choosing the sync root

- The wizard's advanced page defaults to `suggestSyncFolder` = `~/<AppName>` (`folderman.cpp:1281-1284`, `src/gui/newaccountwizard/advancedsettingspagecontroller.cpp:186`).
- The VFS radio button appears only when the best mode is `WindowsCfApi` (`advancedsettingspagecontroller.cpp:179-181`).
- `validateSyncRoot` (217-260):
  - rejects the home directory;
  - requires APFS on macOS — the message is set but the function does not return false, so it looks like a missing `return`;
  - runs `checkPathValidity`;
  - runs the CfApi `pathSupportDetail`.
- `AccountManager::createAccount` creates the root and tags it with xattrs: domain + account uuid (`src/gui/accountmanager.cpp:138-145`, `src/gui/guiutility.cpp:97-145`). Untagging happens on account removal (`accountmanager.cpp:368-370`).
- `NewAccountBuilder` emits `requestSetUpSyncFoldersForAccount(useVfs)` (`newaccountbuilder.cpp:78-81`), which leads to `FolderMan::setUpInitialSyncFolders` (`folderman.cpp:313`).

### Creating space folders

- `FolderMan::loadSpacesAndCreateFolders` (`folderman.cpp:329-375`):
  - runs `prepareFolder` and `setupFavLink` on the root;
  - creates one subfolder per space under `defaultSyncRoot` via `findGoodPathForNewSyncFolder` (1131-1167);
  - calls `addFolderFromScratch` (1216-1246) for each.
- `addFolderFromScratch`:
  - `prepareFolder` runs mkdir + chmod 0700 (`foldermanagementutils.cpp:35-82`);
  - `makeDbName`, `ensureJournalGone`;
  - `bestAvailableVfsMode()` if useVfs;
  - `addFolder`;
  - `setupFavLink` unless CfApi (`src/common/utility_mac.mm:39-58`, Finder sidebar via deprecated `LSSharedFileList`).
- Spaces added later (`onSpacesAdded`) get `useVirtualFiles` hard-coded to `Utility::isWindows() && CfApi available` (`folderman.cpp:477`). The folder wizard has the same CfApi-only gating (`folderwizardselectivesync.cpp:44-49`, `folderwizard.cpp:94, 128-145`).
- `validateFolderDefinition` → `ensureFilesystemSupported` shows a modal APFS-only warning on macOS (`folderman.cpp:527-539`). `validateFolderPath` requires a readable, writable directory (`foldermanagementutils.cpp:103-131`).
- `checkPathValidity` (1068-1092) and `findExistingFolderAndCheckValidity` (1094-1129) require `isWritable()`, no nesting, and no existing `.sync_*.db`; `checkPathForSyncRootMarkingRecursive` reads the xattr sync-root tags (1030-1057).

---

## 4. Socket API / shell integration (`src/gui/socketapi/socketapi.cpp`)

- **Context menu**: `command_GET_MENU_ITEMS` shows the availability actions only if `folder->virtualFilesEnabled() && vfs().socketApiPinStateActionsShown()` (893-962). It combines `vfs().availability()` across the selection and sends `CURRENT_PIN`, `MAKE_AVAILABLE_LOCALLY` and `MAKE_ONLINE_ONLY` items; labels are in `guiutility.cpp:87-95`.
- **Actions**: `command_MAKE_AVAILABLE_LOCALLY` (527-543) and `command_MAKE_ONLINE_ONLY` (546-561) call `vfs().setPinState(path, AlwaysLocal | OnlineOnly)`, then `schedulePathForLocalDiscovery` and a medium-priority enqueue. All hydrate/dehydrate work then happens in the sync engine (section 1).
- **Status**: `command_RETRIEVE_FILE_STATUS` uses `SyncEngine::fileStatus` (403-422). Pushes arrive through `broadcastStatusPushMessage` (387).
- **Path registration**: `REGISTER_PATH` is sent for `defaultSyncRoot` and each folder path (206, 301-314, 967). `FileData::get` maps paths to folders through `FolderMan::folderForPath`, which is case-insensitive on macOS (`folderman.cpp:866-880`).
- **macOS transport**: an `NSConnection` (Distributed Objects) registered under the name `<TeamID>.<orgDomain>.socketApi` (`socketapisocket_mac.mm:247-266`, `guiutility_mac.mm:53-59`). The client is the sandboxed FinderSync extension in the shared app group (`shell_integration/MacOSX/OwnCloudFinderSync/FinderSyncExt/FinderSyncExt.entitlements`).
- **File Provider impact**: `NSConnection` is deprecated. Inside a File Provider folder, menu actions, badges and pinning are normally done by the File Provider and its UI extension, so this protocol would likely be replaced rather than reused.

---

## 5. Local change detection

- **FSEvents watcher** (`src/gui/folderwatcher_mac.cpp:61-108`):
  - one stream per folder root;
  - flags `UseCFTypes | FileEvents | IgnoreSelf`;
  - xattr and owner changes are ignored on purpose (58);
  - the self-test is disabled on macOS (`folderwatcher.cpp:85-92`).
- **What it feeds**: paths → `Folder::slotWatchedPathsChanged` (`folder.cpp:532-598`), which compares mtime/size/inode with the journal and treats a pin mismatch as a real change. Then `LocalDiscoveryTracker` and `_engine->pathTouched`, then a sync.
- **Partial vs full scans**: partial local discovery is allowed only when the watcher is reliable; otherwise a full scan runs, and full scans are also periodic (`folder.cpp:854-872`).
- **How uploads are found**: by the next discovery comparing `lstat` against the journal (`discovery.cpp:742-795`); upload jobs then read the file straight from the folder.
- **Would this still work under `~/Library/CloudStorage/...`?** Not as the upload trigger.
  - FSEvents does fire there, but every write the user makes is already sent by the system to the extension as `createItem`/`modifyItem`. The watcher would duplicate that.
  - Because `IgnoreSelf` only filters the app's own process, writes made on the extension's behalf would come back to the app as "local changes".
  - A full `readdir`/`lstat` walk by the main app would make the system fetch every folder listing from the extension. Checksums (`discovery.cpp:640-650`) or upload reads would download file contents.

---

## 6. Apple-specific code paths (files, paths, folders)

| Location | Effect |
|---|---|
| `src/csync/vio/csync_vio_local_unix.cpp:83, 143-147` | Uses `d_type`; maps `UF_HIDDEN` to hidden. `SF_DATALESS` is not handled. |
| `src/libsync/owncloudpropagator.cpp:564-600` | APFS case/normalization name-clash check via `readdir` with `vfs=nullptr`. |
| `src/libsync/filesystem.cpp:28, 232-301` | Folder tags stored as xattrs (`getxattr`/`setxattr`/`removexattr`), used for sync-root marking. |
| `src/common/syncjournaldb.cpp:82-86` | No WAL under `/Volumes/`. |
| `src/common/utility.cpp:121` (free space via statvfs), `170` (case-insensitive filesystem), `251` (`:`↔`/` display) | macOS filesystem behaviour. |
| `src/common/utility_mac.mm:39-58` | `setupFavLink` adds a Finder sidebar entry (deprecated `LSSharedFileList`). |
| `src/gui/folderman.cpp:529-537` | APFS-only folder check (modal). |
| `src/gui/folderman.cpp:872` | `folderForPath` is case-insensitive on macOS. |
| `src/gui/newaccountwizard/advancedsettingspagecontroller.cpp:226-231` | APFS check on the sync root (missing `return`). |
| `src/gui/folderwatcher.cpp:25, 85-92` and `src/gui/folderwatcher_mac.cpp` | FSEvents; self-test disabled. |
| `src/gui/socketapi/socketapi.cpp:57, 139`, `src/gui/socketapi/socketapisocket_mac.mm`, `src/gui/guiutility_mac.mm:53-59` | Finder Sync IPC (NSConnection + app group). |
| `src/gui/openfilemanager.cpp:111` | `open -R`. |
| `src/gui/application.cpp:160` | Autostart only when installed under `/Applications`. |
| `src/common/filesystembase.cpp:90-109` | `setFileHidden` does nothing on macOS. Temp and DB files are hidden only by the leading dot. |
| `src/libsync/platform_mac.mm` | Sleep/wake notifications and app delegate; no file logic. |

---

## Assumptions that conflict with Apple File Provider

1. **The app writes into the sync folder directly**: placeholders, temp downloads and rename-replace, mkdir, rename, delete/trash, conflict files, `.owncloudsync.log` and the DB (`propagatedownload.cpp:62-82, 780-850`; `propagatorjobs.cpp`; `syncrunfilelog.cpp:41`; `syncjournaldb.cpp:110-132`). With File Provider the system owns the folder, and every such write is a user change sent back to the extension.
2. **Local discovery is `opendir`/`readdir`/`lstat` on the real folder** (`discoveryphase.cpp:203-250`). For File Provider the extension enumerates and the system lays out the folder. A full scan forces folder listings to be fetched, and checksums or uploads force downloads.
3. **Placeholders are files the plugin creates on request** (`Vfs::createPlaceholder` from `PropagateDownloadFile`). File Provider creates them from the extension's enumeration and change notifications. There is no "create placeholder at path" call.
4. **Hydration happens in the main process**: the Windows plugin reads the journal by fileid and runs `GETFileJob` (`vfs_win.cpp:229-275`), and AlwaysLocal hydration goes through `PropagateDownloadFile`. With File Provider, `fetchContents` runs in the sandboxed extension, which needs network access, credentials and DB access of its own.
5. **One exclusive, in-folder SQLite journal** (`syncjournaldb.cpp:258-262`) is the only record of type, etag and fileid. An extension in another process cannot open it.
6. **Pins are stored in the journal and changed through SocketApi** (`socketapi.cpp:527-561`, `vfs.cpp:101-139`). File Provider has its own pinning, eviction and download policies and its own Finder actions.
7. **Change detection by FSEvents plus mtime/size/inode against the journal** (`folder.cpp:532-598`). With File Provider, the extension receives changes as calls, and inode numbers and mtimes may not stay stable across evict/re-download.
8. **The user picks any writable folder** (`advancedsettingspagecontroller.cpp:217-260`, `folderman.cpp:1068-1167`). Sync-root xattrs (`guiutility.cpp:97-145`), `prepareFolder` mkdir+chmod, and the Finder sidebar link all assume an app-managed directory. File Provider domains live at a system-chosen `~/Library/CloudStorage/<App>-<Domain>` path, so the root chooser and its checks don't apply.
9. **The folder layout is defaultSyncRoot/SpaceName per account×space** (`folderman.cpp:329-375, 466-479`). It would map to one File Provider domain per account (spaces as top-level items) or one per space. Either way the Folder→localPath→journal model has to change.
10. **Mode switching deletes placeholders and DB rows directly** (`folder.cpp:656-722`, `vfs.cpp:141-171`). With File Provider this becomes adding or removing a domain.
11. **The Mac UI is gated on `Vfs::WindowsCfApi` or `Utility::isWindows()` throughout**: `advancedsettingspagecontroller.cpp:179/249`, `folderwizard.cpp:94/133-134`, `folderwizardselectivesync.cpp:44`, `accountfolderscontroller.cpp:127/161/224`, `folderman.cpp:477/1237`, `application.cpp:72-75`. `Vfs::Mode` has only `{Off, WindowsCfApi}` (`src/common/vfs.h:116`).
12. **Folder lifetime is tied to Qt.** A main-process `Vfs` object starts and stops with the `Folder`, and its signals (`started`, `needSync`, `error`) are delivered in-process (`folder.cpp:466-501`). File Provider would need an IPC bridge, since the extension can run while the app is closed.
