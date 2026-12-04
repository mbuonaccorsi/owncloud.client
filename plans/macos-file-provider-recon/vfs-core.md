# VFS abstraction and Windows Cloud Files plugin: map for a macOS File Provider plugin

**Repo:** master at `a0eb60333`. Read-only exploration; paths are relative to the repository root.

**Overall model.** The sync engine owns the local tree. It walks the disk, creates placeholders, and writes downloaded data into the sync root itself. The plugin only marks files (placeholder, pinned, in sync) and serves on-demand hydration.

---

## 1. The `OCC::Vfs` interface (`src/common/vfs.h`, `src/common/vfs.cpp`)

### Types
- **`VfsSetupParams`** (`vfs.h:44-93`)
  - Fields:
    - `filesystemPath` (always ends with `/`)
    - `remotePath`
    - a raw `Account*`
    - `journal` (must outlive `stop()`)
    - `providerDisplayName`, `providerName`, `providerVersion`
    - `multipleAccountsRegistered`
    - `baseUrl()`, the space's WebDAV URL
  - `syncEngine()` is a raw pointer, commented "only used by win vfs impl" (83). Only `callbackRename` uses it.
  - It is filled in `Folder::startVfs` (`src/gui/folder.cpp:457-465`).
- **`enum Mode { Off, WindowsCfApi }`** (116). The comment says modes and plugins are one-to-one, "but that's not required".
- **`ConvertToPlaceholderResult { Ok, Locked }`** (118).
  - `Locked` means a Windows oplock failure or sharing violation.
  - The propagator then sets `record._hasDirtyPlaceholder` and emits `seenLockedFile` (`owncloudpropagator.cpp:836-838`), so the file is retried later.
- **`AvailabilityError { DbError, NoSuchItem }`** and `AvailabilityResult = Result<VfsItemAvailability, AvailabilityError>` (138-145).
- **`PinState { Inherited, AlwaysLocal, OnlineOnly, Unspecified }`** (`src/common/pinstate.h:44-80`). The header says it "intentionally mimics CF_PIN_STATE of Windows cfapi".
- **`VfsItemAvailability { AlwaysLocal, AllHydrated, Mixed, AllDehydrated, OnlineOnly }`** (`pinstate.h:96-128`). The numeric order matters: the socket API merge depends on it (`socketapi.cpp:902-911`).

### Virtual methods
All are called on the GUI/main thread unless noted otherwise.

| Method | Line | Purpose / callers |
|---|---|---|
| `mode()` | 151 | Identity |
| `start()` → `startImpl()` | 163, 285 | `start` copies the params and calls `startImpl`. `startImpl` may be async and must emit `started()`. It "must be safe to call multiple times even if a previous start isn't finished" (275-284). Callers: `Folder::startVfs` (`folder.cpp:501`) and `FakeFolder::switchToVfs`. |
| `stop()` | 166 | App quit, `~Folder`, mode switch (`folder.cpp:176, 692, 801`) |
| `unregisterFolder()` | 169 | Folder removal, mode switch (`folder.cpp:693, 802`) |
| `socketApiPinStateActionsShown()` | 177 | Gates the context-menu pin items (`socketapi.cpp:897`). Both plugins return false, so the socket API pin menu is currently dead code. |
| `createPlaceholder(item)` | 180 | Creates a new dehydrated file. Called from `PropagateDownloadFile::start` (`propagatedownload.cpp:342`). |
| `needsMetadataUpdate(item)` | 187 | Discovery hook that forces `UPDATE_METADATA` for unchanged files (`discovery.cpp:756`). Windows uses it to turn plain files into placeholders. |
| `isDehydratedPlaceholder(path)` | 190 | Discovery (`discovery.cpp:829`), `wipeDehydratedVirtualFiles`, tests |
| `statTypeVirtualFile(stat, stat_data)` | 199 | Runs during local discovery on a **QThreadPool worker** (`DiscoverySingleLocalDirectoryJob`, `discovery.cpp:1422`). On Unix `stat_data` is `nullptr` (`csync_vio_local_unix.cpp:112`). On Windows it is `WIN32_FIND_DATA*` (`csync_vio_local_win.cpp:137`). It sets `ItemTypeVirtualFile`, `ItemTypeVirtualFileDownload` or `ItemTypeVirtualFileDehydration` (`csync.h:127-152`); these values are stored in the db. |
| `setPinState(rel, state)` / `pinState(rel)` | 210, 221 | Socket API (`socketapi.cpp:537, 556`), propagator renames/moves/uploads (`propagatorjobs.cpp:255-281`, `propagateremotemove.cpp:136-162`, `propagateuploadcommon.cpp:386-388`), discovery `computePinState` (`discovery.cpp:1435`), folder watcher spurious-change filter (`folder.cpp:578`), mode switch (`folder.cpp:712`) |
| `availability(path)` | 230 | Socket API menu (`socketapi.cpp:918`) |
| `onFileStatusChanged(path, status)` (slot) | 246 | Connected to `SyncEngine::fileStatusChanged` (`folder.cpp:466`). Also called directly for the journal's `-wal`/`-shm` files to mark them excluded (`folder.cpp:472-473`). |
| `updateMetadata(item, path, replacesFile)` (protected) | 264 | Reached only through `OwncloudPropagator::updatePlaceholder`, which is a friend (`owncloudpropagator.cpp:807-826`). During a download, `path` is the **tmp file**, which is converted to a placeholder before it is renamed over the target (`propagatedownload.cpp:794, 837`). |

### Signals
- `started()`.
- `error(QString)`, which puts the folder into `SetupError` (`folder.cpp:494-498`).
- `needSync()`, which enqueues a high-priority sync (`folder.cpp:477-483`).

### Non-virtual helpers
- db-backed pin state: `setPinStateInDb`, `pinStateInDb`, `availabilityInDb` (`vfs.cpp:101-139`). The removed suffix plugin used these; Windows does not.
- `wipeDehydratedVirtualFiles()` (`vfs.cpp:141-172`): deletes `ItemTypeVirtualFile`/`ItemTypeVirtualFileDownload` db rows and calls `FileSystem::remove` on local dehydrated placeholders. It then forces remote discovery.

### Statics
- `modeFromString` / `Utility::enumToString<Vfs::Mode>` (`vfs.cpp:45-69`): `"off"` ↔ `Off`, `"wincfapi"` ↔ `WindowsCfApi`. The strings are stored in config as `virtualFilesMode` (`folder.cpp:1162-1166`) and are also used as the plugin file name.
- `pathSupportDetail(path, mode)` (`vfs.cpp:71-93`): Windows-only checks (not a drive root, NTFS, not a network drive). It returns an empty string on other platforms.

### `VfsPluginManager` (`vfs.h:299-320`, `vfs.cpp:178-280`)
- `isVfsPluginAvailable(mode)` maps the mode to `pluginFileName("vfs", enumToString(mode))`, which is `ownCloud_vfs_<name>` (`src/common/plugin.cpp:27`). `QPluginLoader` then checks:
  - IID is `org.owncloud.PluginFactory`
  - `MetaData.type == "vfs"`
  - `MetaData.version ==` the **exact** client version
  - `loader.load()` succeeds

  The result is cached per mode. The search path is `QCoreApplication::libraryPaths()`, which is logged at `application.cpp:69`.
- `bestAvailableVfsMode()` is hardcoded: `WindowsCfApi` if available, else `Off` (232-236).
- `createVfsFromPlugin()`: `qobject_cast<PluginFactory*>` → `create(parent)` → `qobject_cast<Vfs*>`.
- The plugin interface is `OCC::PluginFactory` with `DefaultPluginFactory<T>` (`src/common/plugin.h:26-48`).

### Build and registration
- `src/common/vfspluginmetadata.json.in` is `{"type":"vfs","version":"@MIRALL_VERSION@"}`. It is configured by `src/common/common.cmake:39` into libsync's binary dir.
- `cmake/modules/OCAddVfsPlugin.cmake` `add_vfs_plugin(NAME SRC LIBS)`:
  - builds a MODULE named `ownCloud_vfs_<NAME>` that links `libsync`;
  - on APPLE it writes the plugin to `owncloud.app/Contents/PlugIns/` and symlinks it into the bin dir for tests (21-25); elsewhere it installs to `KDE_INSTALL_PLUGINDIR`;
  - it adds dependencies from `owncloud` and `cmd`.
- `src/plugins/vfs/CMakeLists.txt` loops over `VIRTUAL_FILE_SYSTEM_PLUGINS` (default `off win`, `CMakeLists.txt:134`).
  - Absolute paths are allowed for out-of-tree plugins.
  - A `<plugin>/test` subdirectory is added automatically when `BUILD_TESTING` is on.
- Factory pattern: `class X : public QObject, public DefaultPluginFactory<MyVfs>` with `Q_PLUGIN_METADATA(IID "org.owncloud.PluginFactory" FILE "vfspluginmetadata.json")` and `Q_INTERFACES(OCC::PluginFactory)`. Examples:
  - `vfs_off.h:58-63`
  - `win/vfs_win_plugin_factory.cpp:15-20`, still misnamed `SuffixVfsPluginFactory`
- `win/CMakeLists.txt` builds only under `if(WIN32)`. It creates an OBJECT library `vfs_plugin_win_static` (linking cldapi, Propsys, WindowsApp), then calls `add_vfs_plugin(NAME wincfapi SRC vfs_win_plugin_factory.cpp LIBS vfs_plugin_win_static)`. **On macOS only `off` is built today.**

### What a new macOS plugin must add
1. A new value in `enum Mode` (`vfs.h:116`).
2. Strings in `modeFromString` and `enumToString`. The string must equal the CMake `NAME`.
3. `src/plugins/vfs/<dir>/CMakeLists.txt` under `if(APPLE)`, calling `add_vfs_plugin(NAME <modestring> ...)`.
4. The directory added to `VIRTUAL_FILE_SYSTEM_PLUGINS`.
5. A `bestAvailableVfsMode` update.
6. A separate target for the File Provider `.appex`. It cannot be the Qt plugin: it is a separate process and is not loaded by `QPluginLoader`.

---

## 2. Windows Cloud Files plugin (`src/plugins/vfs/win/`)

### Structure
- `VfsWin` is a thin public class (`vfs_win.h`) with a `VfsWinPrivate` d-pointer (`vfs_win_p.h:76-135`).
- `VfsWinPrivate` is also the CfAPI callback context. It holds:
  - `_connectionKey`
  - an atomic `_registrationState` (Unregistered / Registering / FinishedRegistration)
  - a static `registrationMutex`
  - a `QHash<TransferKey, HydrationContext*>` that must be touched **only on the GUI thread**
- `HydrationContext` (`vfs_win_p.h:26-71`) holds the state for one transfer: `CfOpdata`, journal QPointer, db record, filesystem path, transmission checksum header, `PlaceholderHydrationDevice*`, `QPointer<GETFileJob>`, and `isDownloadDone`/`isAborted`.
- Files:
  - `callbacks.cpp`: CfAPI callbacks
  - `hydrationdevice.cpp`: write side
  - `validationdevice.cpp`: read-back
  - `utility.{h,cpp}`: `CfOpdata`, `getFileHandle`, `getInfo<>`, `getSidAsString`, `assert_4_KiB_chunk`
  - `cfapi_includes.h`

### Sync-root registration (`VfsWinPrivate::registerFolder`, `vfs_win.cpp:536-758`)
- The id is `providerName!SID!base64(sha1(path))`, with a fallback when the SID is unavailable.
- `AddFolderToSearchIndexer` runs on a worker `QThread` (765-801). The Shell needs the index for cloud-state properties.
- `StorageProviderSyncRootInfo` policies (571-587):
  - HydrationPolicy Full + ValidationRequired + AutoDehydrationAllowed
  - PopulationPolicy **AlwaysFull**: the whole tree is materialised, with no on-demand directory listing
  - InSyncPolicy FileLastWriteTime
  - no hardlinks; `AllowPinning(true)`
  - the display name includes the account and remote path when there are several
- The rest runs inside `StorageFolder::GetFolderFromPathAsync(...).Completed`, i.e. **on a WinRT threadpool thread**:
  - checks the previous registration: legacy id migration, "managed by another sync client", downgrade refusal;
  - `StorageProviderSyncRootManager::Register` (under the mutex);
  - `CfConnectSyncRoot` with flags `BLOCK_SELF_IMPLICIT_HYDRATION` and `REQUIRE_FULL_FILE_PATH`. Callbacks:
    - FETCH_DATA, CANCEL_FETCH_DATA, VALIDATE_DATA
    - NOTIFY_DEHYDRATE and NOTIFY_DEHYDRATE_COMPLETION (log only)
    - FETCH_PLACEHOLDERS and CANCEL_FETCH_PLACEHOLDERS (log only)
    - NOTIFY_RENAME
  - emits `started()` **from that thread** (756). Delivery to `Folder` is queued.
- Errors are emitted through `error(QString)`.
- `stop()` (810-824) busy-spins a `QEventLoop` while the state is Registering, then calls `CfDisconnectSyncRoot`.
- `unregisterFolder()` (826-855) removes the search-indexer scope, then calls `SyncRootManager::Unregister(_registrationId)`.

### Placeholders
- `createPlaceholder` → `createPlaceholderInternal` (912-969): `CfCreatePlaceholders` with `FileIdentity = item._fileId`, size, mtime, and `MARK_IN_SYNC`. It removes an inherited PINNED attribute by setting Unspecified.
- `updateMetadata` (857-910):
  1. `convertToPlaceholder` (145-194): if the file is already a cloud file, return Ok. Otherwise `CfOpenFileWithOplock(EXCLUSIVE)`; a failure with CANNOT_BREAK_OPLOCK or SHARING_VIOLATION returns `Locked`. Then `CfConvertToPlaceholder(fileId, MARK_IN_SYNC)`. If `replacesFile` is set, `propagatePinState` copies the old file's pin.
  2. `CfUpdatePlaceholder` with size and mtime for the Down direction, keeping the read-only attribute.
  3. For `ItemTypeVirtualFileDehydration` it adds the `DEHYDRATE | MARK_IN_SYNC` flags. **Dehydration is therefore driven by the sync engine** through `PropagateDownloadFile::start` (`propagatedownload.cpp:296-311`).
- `needsMetadataUpdate` (971-978) returns true when the file is not yet a placeholder.
- `isDehydratedPlaceholder` (980-997) checks for the `PARTIAL` / `PARTIALLY_ON_DISK` state from the attribute tag.
- `statTypeVirtualFile` (999-1029):
  - directories → `ItemTypeDirectory`
  - placeholder + partial + PINNED → `ItemTypeVirtualFileDownload`
  - placeholder + partial → `ItemTypeVirtualFile`
  - placeholder + full + UNPINNED → `ItemTypeVirtualFileDehydration`
  - placeholder + full → `ItemTypeFile`

  **This is how a user's pin change in Explorer becomes a sync action.**

### Pin state and status
- Pin states are stored **as NTFS file attributes**, not in the db.
  - `setPinState` uses `CfSetPinState(... RECURSE)` (1031-1067). For `Inherited` on a missing path it returns true, because `PropagateLocalRename` calls it for the old path.
  - `pinState` reads `FILE_ATTRIBUTE_PINNED` / `FILE_ATTRIBUTE_UNPINNED` (1069-1087).
- `availability` (1089-1154):
  - takes hydrated/dehydrated counts from the db (`hasHydratedOrDehydratedFiles`);
  - reports AlwaysLocal by reading the Shell property `System.StorageProviderState`;
  - never reports OnlineOnly ("we don't have the info").
- `onFileStatusChanged` (1166-1223):
  - Excluded ↔ `CF_PIN_STATE_EXCLUDED`/`INHERIT`;
  - UpToDate ↔ `CfSetInSyncState`. Explorer renders these as overlays.

### Hydration request lifecycle (step by step)
1. A user process opens a dehydrated file. Windows calls `callbackFetchData` on a **CfAPI OS thread** (`callbacks.cpp:35-65`).
   - It computes the required range, extending it by the optional range if adjacent.
   - It reads the path and `fileId = info->FileIdentity`.
   - It posts to the GUI thread with `QMetaObject::invokeMethod(callbackContext, ..., Qt::QueuedConnection)`.
2. `VfsWinPrivate::startFetchData` runs on the GUI thread (`vfs_win.cpp:223-280`):
   - looks up the db record **by fileId** (`getFileRecordsByFileId`); if none, it sends `STATUS_CLOUD_FILE_NOT_IN_SYNC`;
   - if the db size differs from the placeholder size, it calls `restartHydration` with the new size, or fails the request;
   - otherwise it creates a `HydrationContext` and a `PlaceholderHydrationDevice` (a write-only `QIODevice`);
   - it starts a `GETFileJob` on the **main process's Account/QNAM**: `params.account`, `baseUrl()`, `remotePath + record._path`, empty etag ("any revision is fine"), resume offset, expected length, high priority;
   - it registers the context by TransferKey.
3. As data arrives, `PlaceholderHydrationDevice::writeData` (`hydrationdevice.cpp:40-86`) buffers it and pushes chunks of about 4 MB (`4_KiB * 1000`, or the final remainder) with `CfExecute(TRANSFER_DATA)`. It also calls `CfReportProviderProgress` for the Explorer copy dialog.
4. `HydrationContext::downloadJobDone` (`vfs_win.cpp:282-364`):
   - on abort: return;
   - on 404: NOT_IN_SYNC;
   - on content-length mismatch: if the new size is 0 but the old size was not (the item "might now be a folder"), emit `needSync()` and NOT_IN_SYNC; otherwise update the record size and call `restartHydration`;
   - on other errors: UNSUCCESSFUL;
   - on success: update the record's etag and mtime, capture the checksum header (OC-Checksum or Content-MD5), set `isDownloadDone`, emit `downloadDone()`.
5. Windows calls `callbackValidateData` (OS thread), which posts `startValidateData` (393-408). If the context is unknown, it restarts hydration. It waits for `downloadDone` if needed. Only whole-file validation is supported.
6. `ensureContentChecksum` (420-443):
   - reuses the transmission checksum if its type matches the account's preferred upload checksum;
   - otherwise computes one by reading back through `PlaceholderValidationDevice` (`CfExecute(RETRIEVE_DATA)` in 4 KiB-aligned reads, `validationdevice.cpp:28-56`).
7. `validateTransmissionChecksum` (445-507):
   - on success: `CfExecute(ACK_DATA, SUCCESS)`, set the mtime from the db, update the inode, set `record._type = ItemTypeFile`, call `journal->setFileRecord`, call `onFileStatusChanged(UpToDate)`, delete the context;
   - on failure: ACK with `STATUS_CLOUD_FILE_VALIDATION_FAILED`.
8. Cancel: `callbackCancelFetchData` (OS thread) posts `cancelFetchData` (366-381), which aborts the reply and deletes the context.

**Takeaways**
- On-demand hydration **bypasses SyncEngine and the propagator**: it is a direct GET plus a journal write, running concurrently with syncs.
- There is no timeout (TODO at 362).
- A second, sync-engine-driven path exists: pin set to AlwaysLocal → discovery yields `ItemTypeVirtualFileDownload` → the next sync downloads through `PropagateDownloadFile` (tmp file, then `updatePlaceholder` converts the tmp file, then rename).
- Dehydration: pin set to OnlineOnly → `ItemTypeVirtualFileDehydration` → `updateMetadata` with the DEHYDRATE flag. The dehydrate callbacks only log.

### Threading model
- CfAPI callbacks arrive on OS threads and are marshalled to the GUI thread with queued `invokeMethod`.
- **Exception:** `callbackRename` (`callbacks.cpp:130-158`) runs synchronously on the OS thread. It calls `vfs->isDehydratedPlaceholder` and `params().syncEngine()->isExcluded(newPath)` there (the only use of `syncEngine()`), then ACKs the rename. It vetoes with `STATUS_CLOUD_FILE_NOT_SUPPORTED` when a dehydrated file would be renamed to an excluded name.
- `started()` and `error()` are emitted from the WinRT completion thread.
- The search indexer runs on its own `QThread`.
- `statTypeVirtualFile` runs on discovery `QThreadPool` threads.
- Everything else (pin state, metadata, placeholders, hydration contexts, network) runs on the GUI thread.

---

## 3. The `off` plugin: the minimal contract

`src/plugins/vfs/off/vfs_off.{h,cpp}` (about 95 lines; CMake is one line, `add_vfs_plugin(NAME off SRC vfs_off.cpp)`):
- `mode` returns `Off`.
- `stop`, `unregisterFolder` and `onFileStatusChanged` are no-ops.
- `startImpl` emits `started()` synchronously.
- `createPlaceholder` returns `{}`.
- `needsMetadataUpdate`, `isDehydratedPlaceholder`, `statTypeVirtualFile` and `socketApiPinStateActionsShown` return false.
- `setPinState` returns true; `pinState` returns AlwaysLocal; `availability` returns AlwaysLocal.
- `updateMetadata` only applies the read-only bit from remote permissions (`setFileReadOnlyWeak`) and returns Ok.
- The factory `OffVfsPluginFactory` is in the header.

That is 13 pure virtuals plus the factory: the full required surface.

---

## 4. Places that switch on `Vfs::Mode` or hardcode `WindowsCfApi`

Each entry says what a macOS case would need.

### Core
- `src/common/vfs.cpp:45-69`: add the mode string.
- `vfs.cpp:71-93` `pathSupportDetail`: needs a macOS rule. The File Provider domain path is chosen by the OS.
- `vfs.cpp:232` `bestAvailableVfsMode`: must return the new mode.
- `vfs.cpp:143` `wipeDehydratedVirtualFiles` skips only Off. On macOS, deleting files inside a File Provider domain would count as user deletes, so it needs a plugin override or a different flow.

### libsync
- `src/libsync/discovery.cpp:388, 436`: `mode() != Off && pin != AlwaysLocal` makes new or type-changed remote items virtual. This is generic. Under File Provider, the extension rather than discovery would create the items.
- `src/libsync/propagatedownload.cpp:313`: Off downgrades virtual items to normal files. Generic.
- `src/libsync/theme.cpp:182`: the About box prints the mode string. Fine as is.

### GUI
- `src/gui/application.cpp:72-76`: startup log "VFS windows plugin is available". Add a mac line.
- `src/gui/FoldersGui/accountfolderscontroller.cpp`:
  - 127: creates the Enable/Disable VFS action, or removes the "choose sync" action when VFS is forced, only for `WindowsCfApi`;
  - 161: `onEnableVfs` bails out unless `WindowsCfApi`;
  - 224: `pathSupportDetail(..., WindowsCfApi)`.

  Generalise all three to "mode != Off".
- `src/gui/folderman.cpp:477`: auto-added Spaces use VFS only if `Utility::isWindows() && isVfsPluginAvailable(WindowsCfApi)`. Needs a mac branch.
- `folderman.cpp:1231`: generic (best mode).
- `folderman.cpp:1237`: skips `Utility::setupFavLink` (the macOS Finder sidebar link, `utility_mac.mm:39`) for CfApi. A File Provider domain appears in Finder's Locations automatically, so skip it too.
- `src/gui/folderwizard/folderwizard.cpp:94, 134`: forced-VFS logic and the selective-sync page visibility compare against `WindowsCfApi`. Generalise.
- `src/gui/folderwizard/folderwizardselectivesync.cpp:44`: the "use virtual files" checkbox shows only if the CfApi plugin is available. Generalise.
- `src/gui/newaccountwizard/advancedsettingspagecontroller.cpp:179, 249`: `_vfsIsAvailable = (best == WindowsCfApi)`, and the root-path check uses `WindowsCfApi`. Generalise. The local-path picker also conflicts with File Provider's OS-chosen location.
- `src/gui/folder.cpp`:
  - 443: `OC_ENFORCE` mode
  - 450: path check
  - 634-637 and 705: `setVirtualFilesEnabled` / `changeVfsMode`, generic
  - 1096: `virtualFilesEnabled`
  - 1162-1166: config load

  `changeVfsMode` (656-720) wipes dehydrated files, stops and unregisters, swaps the plugin, and restarts, all **at the same local path**. Under File Provider the folder moves, so this becomes a migration.
- `src/gui/folder.cpp:601-627` `implicitlyHydrateFile`: **no callers remain** since the suffix plugin was removed. It is a sync-engine-driven hydration path (mark the db row `ItemTypeVirtualFileDownload`, then schedule a sync) that a macOS design could revive.
- `src/gui/socketapi/socketapi.cpp:527-560` (`MAKE_AVAILABLE_LOCALLY` / `MAKE_ONLINE_ONLY`) and 893-960 (pin menu): generic, but hidden because `socketApiPinStateActionsShown()` returns false.

### Tests
- 12 sync tests add `"Vfs::WindowsCfApi dehydrated"` data rows when `isVfsPluginAvailable(WindowsCfApi)`: `testsyncengine`, `testsyncmove`, `testpermissions`, `testblacklist`, `testdownload`, `testlocaldiscovery`, `testlockedfiles`, `testremotediscovery`, `testsyncconflict`, `testsyncdelete`, `testuploadreset`, `testdatabaseerror`. (`testsyncconflict` also adds a hydrated row.)
- Mode-specific `QSKIP`s and branches:
  - `testsyncengine.cpp:210` (selective sync unsupported) and 459
  - `testpermissions.cpp:94, 385, 512`
  - `testdatabaseerror.cpp:46`
  - `testblacklist.cpp:87`
  - `testsyncmove.cpp:229-240, 955-976, 991-1037`
- `test/CMakeLists.txt:77-86`: `WinVfsTest`, WIN32 only, requires CldApi.dll, links `vfs_plugin_win_static`.
- `test/testutils/syncenginetestutils.h:575` / `.cpp:872-910`: `FakeFolder(FileInfo, Vfs::Mode, filesAreDehydrated)`.

---

## 5. Tests: how VFS is tested and what is reusable

### `test/testwinvfs.cpp` (798 lines)
- Links the static Windows plugin and calls CfAPI directly in helpers: `isPlaceholder`, `isPlaceholderWithOnDiskSize`, `setPinState` with a recursion flag, `markForDownload` (sets the db row to `ItemTypeVirtualFileDownload` and schedules remote discovery).
- `hydratePlaceholderSynchronously` (75-101) runs `CfHydratePlaceholder` on a worker `QThread` while the main thread spins a `QSignalSpy` event loop. This works because hydration is served on the GUI thread through the in-process `FakeAM`.
- Scenarios worth porting as behaviour specs for a macOS plugin:
  - placeholder creation and hydration, including remote size change, 404 and retries (121-271)
  - hydration through a pin or a db mark, and pin-state persistence across remote changes (273-333)
  - move and delete of placeholders (335)
  - metadata update (392)
  - conflicts (437)
  - rename cases with pin/db changes (497)
  - dehydration through unpin (574)
  - wiping placeholders when switching to Off (653)
  - `availability()` (705)
  - converting existing hydrated files to placeholders on switching to VFS (754)
  - `isDehydratedPlaceholder` for 0-byte files (774)

### `test/testutils/syncenginetestutils`
- `FakeFolder` creates the plugin through `VfsPluginManager` (`.cpp:891`).
- `switchToVfs` (`.cpp:919-971`):
  - stops and unregisters any old instance;
  - builds `VfsSetupParams` (provider `"OC-TEST"`, `remotePath "/"`) on a `QTemporaryDir`;
  - connects `fileStatusChanged`; `error` asserts;
  - starts the plugin and waits for `started()`;
  - then sets the root pin state (OnlineOnly if dehydrated, else AlwaysLocal) in both the db and the plugin.
- `FakeAM` (`.cpp:819`, with `setServerOverride` for error injection) and `FakeGetReply` (Range support, `.cpp:574-680`) form an in-memory WebDAV server.
- `currentLocalState()` / `FileInfo::isDehydratedPlaceholder` call `vfs()->isDehydratedPlaceholder` (`.cpp:1020-1076`), and comparisons ignore content for placeholders (`.h:274-291`).
- **Reusable:** the fake server, the remote modifier, the data-driven `vfsMode` rows, and pin-state setup.
- **Not directly reusable for File Provider:** FakeFolder needs the sync root to be any temp dir that the test and engine write into directly. A real File Provider domain cannot be rooted in a temp dir and needs a signed, registered extension. A macOS plugin would need its platform calls (NSFileProviderManager, XPC) behind a seam that tests can mock, plus a separate entitlement-signed integration harness.

### GUI tests
- `test/gui/tst_vfs/test.feature` scenarios: Disable/Enable VFS (with selective sync in between), copy/paste of virtual files, moving virtual files, fast toggling.
- **It is tagged `@skipOnLinux`, and `.github/workflows/gui-tests.yml` runs only on `ubuntu-latest` with `~@skipOnLinux` (lines 25, 157). So tst_vfs never runs in CI.**
- `test/gui/shared/steps/vfs_context.py`: "placeholder exists" means size-on-disk == 0; "downloaded" means size-on-disk == file size. Both use `FilesHelper.get_file_size_on_disk` (`test/gui/shared/scripts/helpers/FilesHelper.py:95-101`), which is Windows-only (`GetCompressedFileSizeW`) and raises `OSError` elsewhere.
- Other VFS steps and page objects that are reusable:
  - `sync_context.py:78, 105` (enable/disable virtual file support)
  - `SyncConnection.enable_vfs` / `disable_vfs` (objectName `enableVfsAction`, `confirmDisableVfsDialog`, `disableVfsButton`)
  - `SyncConnectionWizard.VFS_CHECKBOX`
  - `AccountConnectionWizard.VIRTUAL_FILE_RADIO_BUTTON` (`useVfsRadioButton`)
  - `account_context.py:231` "VFS option should be selected by default for Windows"
- A mac port would use `st_blocks` or a File Provider download-status resource value, and the domain path.
- GUI tests now run with CuteCumber (commit b58f10492) rather than Squish; the Python still uses the `squish.` API.

---

## 6. The removed suffix plugin (commit `8695b84c8`, PR #12174, 32 files, −2025 lines)

### Hooks it used that Windows does not
- `Vfs::fileSuffix()` and `Vfs::underlyingFileName()`, used in `socketapi.cpp` (`FileData`, `folderRelativePathNoVfsSuffix`), `syncfilestatustracker.cpp` (exclusion check), and `syncengine.cpp` (empty-suffix error).
- A reserved `.owncloud` suffix exclude in `csync_exclude.cpp` (`CSYNC_FILE_EXCLUDE_RESERVED`).
- About 170 lines of suffix-aware discovery logic in `discovery.cpp`/`.h` (`isVfsWithSuffix`, `chopVirtualFileSuffix`, `addVirtualFileSuffix`):
  - suffixed/unsuffixed entry merging and `nameOverride`
  - recreating deleted virtual files
  - rename-to-hydrate and rename-to-dehydrate detection (`ItemTypeVirtualFileDownload`/`ItemTypeVirtualFileDehydration`)
- Suffix-specific moves in `propagateremotemove.cpp`, and cleanup of the old virtual file after a download in `propagatedownload.cpp`.
- **db-backed pin states** (`setPinStateInDb` / `availabilityInDb`).
- **Implicit hydration through the sync engine:** a macOS `QFileOpenEvent` on a `.owncloud` file, caught in `Application::eventFilter`, called `Application::openVirtualFile`, which called `Folder::implicitlyHydrateFile`. That set `ItemTypeVirtualFileDownload` in the db and scheduled a sync; the file opened after `syncFinished`. It registered a UTI and `CFBundleDocumentTypes` in `src/gui/MacOSXBundleInfo.plist`.
- Config migration from `usePlaceholders` to `WithSuffix` in `folder.cpp`.
- The plugin itself was about 150 lines (`git show 8695b84c8^:src/plugins/vfs/suffix/vfs_suffix.cpp`). It created 1-byte placeholder files and stored pin states in the db.

### Relevance
It is the precedent for a plugin that keeps pin state in the db and lets the sync engine do all downloads, with no in-process streaming, and it was the mechanism previously used on macOS.

---

## 7. Design assumptions that are Windows-specific or don't fit Apple File Provider (`NSFileProviderReplicatedExtension`)

1. **Ownership of the tree is inverted.**
   - Today the client's discovery reads the disk (`csync_vio_local_*`), and the propagator creates placeholders and writes downloads into the sync root (tmp file, then convert to placeholder, then rename, `propagatedownload.cpp:794-837`).
   - Under File Provider, the OS owns the domain directory and builds it from the extension's enumerators (working set plus `signalEnumerator`) and `fetchContents`. Writes by the main app into the domain directory look like user edits and come back to the extension as `createItem`/`modifyItem`.
   - So `createPlaceholder`, `updateMetadata`, `needsMetadataUpdate`, `statTypeVirtualFile` and `wipeDehydratedVirtualFiles` have no direct equivalent. The local-to-server direction arrives as extension callbacks, not from local discovery.
2. **Hydration is assumed to run in-process.** Windows hydration uses the main process's `Account`/QNAM, credentials, journal and GUI event loop (`startFetchData`). A File Provider extension runs sandboxed in another process, so it needs one of:
   - an XPC channel back to the app. The only existing app↔extension IPC is the Finder Sync `NSConnection` in `src/gui/socketapi/socketapisocket_mac.mm`, gated by `SOCKETAPI_TEAM_IDENTIFIER_PREFIX` (`CMakeLists.txt:136-138`);
   - its own network stack, with shared keychain and app-group credentials.

   `fetchContents` also expects a finished file URL plus `NSProgress`, not a 4 KiB-aligned chunk stream with a separate validate callback.
3. **The journal sits inside the sync root.** `SyncJournalDb::makeDbName` puts `.sync_*.db` inside the local folder (`syncjournaldb.cpp:110-122`), and Windows marks `-wal`/`-shm` as excluded (`folder.cpp:470-473`). Inside a File Provider domain these would become synced items. An extension in another process would also need concurrent SQLite access through an app-group container.
4. **The local path is user-chosen.** `VfsSetupParams.filesystemPath`, `pathSupportDetail` (NTFS / drive / network), the folder and account wizards, and the in-place `changeVfsMode` all assume a path the user picks. File Provider domains live where the OS puts them (`~/Library/CloudStorage/...`, `getUserVisibleURL`). Switching modes means relocating data.
5. **Pin states are modelled on `CF_PIN_STATE`** and stored as file attributes that discovery reads back as item types. File Provider has no pinned/unpinned attribute that `stat` could read. The mapping would be `requestDownload`/`evictItem` on `NSFileProviderManager`, plus whatever per-item content policy the target macOS SDK offers (check availability for the deployment target). The db-backed pin helpers already in `Vfs` are the natural store.
6. **Status.** `onFileStatusChanged` pushes in-sync and excluded state onto files. Under File Provider, status comes from item properties and decorations, refreshed with `signalEnumerator`. Finder Sync badging inside File Provider domains is limited.
7. **Item identity fits well.** Windows stores the ownCloud `fileId` as the placeholder's FileIdentity and looks records up with `getFileRecordsByFileId`. This maps naturally onto `NSFileProviderItemIdentifier`.
8. **Smaller points:**
   - Async `startImpl` + `started()`/`error()` fits `NSFileProviderManager.add(domain)`, and `unregisterFolder` fits `remove(domain)`. Check the remove mode, since removing a domain can delete local data.
   - `ConvertToPlaceholderResult::Locked` and `_hasDirtyPlaceholder` are oplock concepts with no File Provider equivalent.
   - PopulationPolicy AlwaysFull means the client never handled on-demand directory listing. File Provider enumeration is on demand by nature.
   - Always posting OS callbacks to the GUI thread (queued `invokeMethod`) is a good pattern to keep for XPC callbacks.
   - `callbackRename` calling the engine off the GUI thread is a thread-safety smell; don't copy it.
   - Plugin `version` metadata must match the client exactly, so the Qt-side plugin always ships with the client. The `.appex` is a separate bundle, signed with its own entitlements, and is not a `QPluginLoader` plugin.
