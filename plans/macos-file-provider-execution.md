# Execution blueprint: macOS File Provider VFS

Companion to `plans/macos-file-provider-vfs.md` ("plan §n"). Written by the lead architect on 2026-12-01 after fresh recon. Where this file and the plan disagree, this file wins. It is binding for every implementer: the **Contracts** section's names are fixed; changes go through the architect.

## Build/test shorthand (every package)

`WT` is your worktree path (always spell it `/Users/mbuonaccorsi/Repos/...`, capital R).

```
D=/Users/mbuonaccorsi/Repos/owncloud.client/build-deps   # see $D/README.md
BUILD : $D/oc-build.sh $WT $WT/build-fp -DBUILD_FILE_PROVIDER=ON
TEST  : $D/oc-test.sh $WT/build-fp -E "FolderWatcher|Utility" [-R <Name>Test]
OFF   : $D/oc-build.sh $WT $WT/build-off && $D/oc-test.sh $WT/build-off -E "FolderWatcher|Utility"
```
- Baseline: 34/34 tests green. CredentialManagerTest is excluded by the script (fails locally for keychain reasons; not yours).
- If a newly added file isn't picked up, delete the build dir and rebuild.
- **Hard rule: never launch a built owncloud.app, never run `pluginkit -a`/`-e`, never call NSFileProviderManager for real from a worktree build.** Worktree builds carry the stock identity `com.owncloud.desktopclient` and would interfere with the user's installed ownCloud client. Live steps only run from the branded `build-dev` in the live gates.
- Recon notes with path:line detail: `plans/macos-file-provider-recon/` (older) and the two fresh files referenced in your brief.

## Approach (deltas from the plan)

The plan's architecture stands: thin Swift extension → NSXPC → `mac` VFS plugin in the Qt app; one domain per account; idle `Folder` engine. Six changes:

1. **Stub local path** (replaces plan §2.4 "local path is an output"). A File Provider folder's `FolderDefinition::localPath` is a real, always-existing stub directory `<ConfigFile::configPath()>fileprovider/<accountUuid>/<folderId>/`. The journal lives inside it with the normal relative `makeDbName`. So `validateFolderDefinition`, the APFS check, `FolderBuilder::buildEngine`, `slotDiscardDownloadProgress` work unmodified; settings never reference `~/Library/CloudStorage` (so the launch-time "dead folder deleted from settings" trap can't fire); stray engine activity hits an empty private dir. The Finder-visible path is `Vfs::filesystemRoot()`, surfaced as `Folder::userVisiblePath()`. `ConfigFile::configPath()` is used because the test loader already redirects it (`test/testutils/testutilsloader.cpp:16`).
2. **`bestAvailableVfsMode()` is NOT changed.** New `VfsPluginManager::preferredVfsModeForNewFolders()` returns WindowsCfApi, else MacFileProvider, else Off; only folder-creation paths use it. Wizard default stays `SYNC_ALL` on macOS unless the theme forces VFS. Explicit refuse-guard in `setVirtualFilesEnabled`/`changeVfsMode` when either side is `MacFileProvider`.
3. **Scan trigger and etag decoupled.** `SpacesManager::spaceChanged` is only a "scan now" signal. The scanner compares `spaces.last_root_etag` with the WebDAV `getetag` of the Space root's self entry from its own PROPFIND, never `Space::eTag()`. Test seam: `SpaceService::requestScan()`.
4. **Errors cross the wire in our own domain**: `NSError(OCFPErrorDomain, OCFPErrorCode, userInfo {OCFPErrorItemKey: item dict, NSLocalizedDescriptionKey})`; Swift converts to `NSFileProviderError` (collision / rejected deletion need an `NSFileProviderItem`, which only exists in the extension).
5. **No throwaway Phase 0 spike.** Real extension, host, adapter and `mac_sign_dev` are built certificate-free (ad hoc `-`) and unit-tested behind three seams: `BackendService`, `FileProviderHost`, and an in-process anonymous-`NSXPCListener` loopback. Plan Phase 0's questions become **Live Gate L1**. XPC transport confined to `fileproviderhost_mac.mm`, `xpcbackendadapter_mac.mm`, `BackendConnection.swift`, `ServiceSource.swift` (so the Unix-socket fallback stays affordable).
6. **`SpaceService` interface** (per-Space `BackendService` + control) so `DomainController` and `SpaceBackend` can be built in parallel.

### Recon traps and their resolution

| Trap | Resolution |
|---|---|
| `validateFolderDefinition` needs existing writable path + APFS | Stub directory (1). No change to validation. |
| Launch deletes the folder from settings if `addFolder` fails | Stub always exists; `addFoldersFromConfigByAccount` also re-creates it (`prepareFolder`) for mac-mode definitions and never appends them to `deadFolders`. |
| `bestAvailableVfsMode` flips wizard default / lets classic folders switch | (2) + refuse-guard. |
| `PUTFileJob`/`MoveJob`/`DeleteJob` not exported | Add `OWNCLOUDSYNC_EXPORT` (Wave 0). |
| `UploadDevice` not exported | Not needed: `PUTFileJob` takes `std::unique_ptr<QIODevice>` → a `QFile` on the dup'ed fd. |
| `DiscoverySingleDirectoryJob` / `propertyMapToRemoteInfo` not reusable | `remotelisting.cpp` carries its own ~40-line mapping into `RemoteItem`; `discoveryphase.cpp` untouched. |
| No ARC precedent | `-fobjc-arc` via `set_source_files_properties(... COMPILE_OPTIONS)` on the plugin's `.mm` files only. |
| `Space::eTag()` ≠ root etag | (3). |
| No SpacesManager test seam | `requestScan()`. |
| FakeAM has no If-Match on PUT | Opt-in `FakeAM::setHonourIfMatch(bool)`, default false. |
| ownsql has no rollback | `ItemStore::Transaction` RAII issues `ROLLBACK` via a plain `SqlQuery`. |
| ownsql deletes the db on failed quick_check | Accepted: fresh store → new `store_uuid` → old anchors answer `syncAnchorExpired`. `ItemStore::open` reports `isFresh()`; `DomainController` re-creates `spaces` rows and signals the working set. ItemStore sets its own pragmas (WAL, `synchronous=NORMAL`). |
| `socketapi.cpp:357` dereferences engine | `FolderMan::connectFolder` skips all SocketApi hook-ups for `!usesSyncEngine()`. |
| `addFolderFromGui` writes journal via `updateSelectiveSyncExclusions` | Skipped for this mode. |
| `Vfs::stop()` before `unregisterFolder()` in `wipeForRemoval` | `DomainController` survives its last detach; destroyed only by the last `removeSpace` or at `QCoreApplication::aboutToQuit`. "App not running" disconnect issued at `aboutToQuit`. |
| Plugin can't see `AccountState` (GUI lib) | New `Vfs::setHostState(HostState)` virtual; `Folder` pushes Online/Offline/SignedOut/Paused. |
| Unit tests would hit real `NSFileProviderManager` | Env `OWNCLOUD_FILEPROVIDER_TEST_ROOT=<dir>` makes the host factory return `LoopbackFileProviderHost` (domain root = plain dir under it). |

### Rejected alternatives
- Phase 0 spike first: can't run without a cert; code thrown away.
- Store the CloudStorage path in the definition + skip validation: engine/builder take the path before `started()`; path may be absent at launch; accidental engine run would write into the domain.
- Return `MacFileProvider` from `bestAvailableVfsMode()`: 8 callers, 2 silently change behaviour.
- PUT/MOVE/DELETE via `SimpleNetworkJob`: duplicates header/etag handling.
- Extract `propertyMapToRemoteInfo` into libsync: edits upstream discovery code.
- Build the appex with `swiftc` custom commands: loses `xcodebuild test`, departs from convention.
- `DomainController`+`SpaceBackend` in one package: one XL critical-path package.
- Globbing plugin sources: `src/plugins/vfs/CMakeLists.txt:1-2` warns against it → fixed planned-file list filtered by `EXISTS` (replaced by explicit lists in W5-C).

## Files (deltas; plan §3.1–3.4 is the base)

| Path | C/M | Responsibility |
|---|---|---|
| `CMakeLists.txt` | M | `BUILD_FILE_PROVIDER` (APPLE, default OFF); cache `OC_CODESIGN_IDENTITY` (default `-`) and `OC_DEVELOPMENT_TEAM` (default: prefix minus trailing dot); appends `mac` to a non-cache copy of the plugin list. |
| `src/common/vfs.{h,cpp}` | M | Mode + strings, `usesSyncEngine()`, `filesystemRoot()`, `BackendState` + `backendStateChanged`, `HostState` + `setHostState()`, params `folderId`/`spaceId`/`folderDisplayName`, `preferredVfsModeForNewFolders()`, early return in `wipeDehydratedVirtualFiles`. `bestAvailableVfsMode()` unchanged. |
| `src/libsync/putfilejob.h`, `propagateremotemove.h`, `propagateremotedelete.h` | M | Export macro. |
| `src/plugins/vfs/mac/CMakeLists.txt`, `test/CMakeLists.txt` | C | OBJECT lib `vfs_plugin_mac_static` + `add_vfs_plugin(NAME macfileprovider ...)`; planned-file lists filtered by `EXISTS`; ARC on `.mm`; defs `OC_FP_APP_GROUP`, `OC_FP_EXTENSION_BUNDLE_ID`, `OC_FP_TEAM_ID`; tests link the OBJECT lib and `SQLite::SQLite3`. |
| `src/plugins/vfs/mac/{fptypes.h, backendservice.h, spaceservice.h, fileproviderhost.h, itemstore.h}` | C | Contracts. |
| `src/plugins/vfs/mac/vfs_mac.*`, `vfs_mac_plugin_factory.cpp` | C | As plan. |
| `src/plugins/vfs/mac/itemstore.cpp` | C | Plan §2.3 (+ `uploads` table, schema v2, Wave 5). |
| `src/plugins/vfs/mac/{remotelisting, transfermanager, conflictpolicy, spacebackend, remotechangescanner, domaincontroller}.*` | C | As plan. |
| `src/plugins/vfs/mac/{fileproviderhost_mac, xpcbackendadapter_mac}.{h,mm}` | C | As plan. |
| `src/plugins/vfs/mac/fileproviderhost_loopback.{h,cpp}`, `fileproviderhost_factory.cpp` | C | Directory-backed host recording calls; factory picks it when `OWNCLOUD_FILEPROVIDER_TEST_ROOT` is set. |
| `shell_integration/MacOSX/OwnCloudFileProvider/**` | C | Plan §3.2. Entitlements are a CMake-configured `.in`. |
| `shell_integration/MacOSX/CMakeLists.txt` | M | `add_subdirectory(OwnCloudFileProvider)` when ON; pass `DEVELOPMENT_TEAM` to the Finder Sync build when set. |
| `admin/osx/{owncloud.entitlements.in, sign_dev.sh, install_dev.sh, setup_dev_branding.sh}`, `cmake/modules/OCMacDevSign.cmake` | C | Dev signing/install; script writing gitignored `branding/OEM.cmake` + `branding/theme` symlink. |
| `src/gui/folder.{h,cpp}` | M | `canSync` gate, `startVfs` branch, `userVisiblePath()`, `shortGuiLocalPath()`, refuse-guard, stub cleanup in `wipeForRemoval`; later `setHostState`/`backendStateChanged`. |
| `src/gui/folderman.cpp` | M | Stub path, mode decided first, launch tolerance, `connectFolder` gating, `onSpacesAdded`, initial folders; later mode switching. |
| `src/gui/socketapi/socketapi.cpp` | M | Defensive `usesSyncEngine()` guards only. |
| `src/gui/newaccountwizard/**`, `src/gui/folderwizard/**`, `src/gui/FoldersGui/accountfolderscontroller.cpp`, `src/gui/application.cpp` | M | Opt-in UI. |
| `test/testutils/syncenginetestutils.{h,cpp}` | M | `setHonourIfMatch`; later TUS fakes if missing. |
| `test/testfoldermanfileprovider.cpp`, `test/CMakeLists.txt` | C/M | Folder regression test, registered only when `BUILD_FILE_PROVIDER`. |
| `test/fileprovider/probe/**` | C | `owncloud-fpprobe`: real `DomainController` + `MacFileProviderHost` against FakeAM, in the app bundle for scripted live gates. |
| `src/libsync/tusuploadjob.*`, `propagateuploadtus.*` | C/M | Plan Phase 5. |
| `docs/` dev guide, `changelog/unreleased/*`, `.github/workflows/conan-build.yml` | C/M | Final wave. |

## Data flow (deltas from plan §4)
- **Folder creation:** `FolderMan` picks mode first, sets `localPath` to the stub, normal flow runs. `Folder::startVfs` → `VfsMac::startImpl` → `DomainController::forAccount(account)->attachSpace(...)` → host `addDomain` / `domainRootPath` / `connectBackend` → `SpaceService::start` (depth-0 PROPFIND) → `started()`. `Folder` sets `_vfsIsReady`, state `Success`; skips watcher, WAL marking and enqueue.
- **Errors:** backend `FileProvider::Error{code, message, optional item}` → adapter → `NSError(OCFPErrorDomain)` → Swift `ErrorMapping` → `NSFileProviderError`.
- **Remote changes:** `spaceChanged(space)` → `SpaceService::requestScan()` → PROPFIND root; self etag == `last_root_etag` → stop; else plan §2.3 walk → commit → `host->signalEnumerator`.
- **Quit:** `aboutToQuit` → cancel transfers → `host->disconnect(temporary)` → close store.

## Contracts (binding)

### `shell_integration/MacOSX/OwnCloudFileProvider/Shared/OCFileProviderKeys.h`
- `OCFP_PROTOCOL_VERSION 1`; `OCFPErrorDomain = @"OCFPErrorDomain"`.
- Service name `<extension bundle id>.backend`. Bell name `<app group>.fileprovider.wants-backend`.
- `NS_ENUM OCFPErrorCode` (1-based): NoSuchItem, ServerUnreachable, NotAuthenticated, SyncAnchorExpired, PageExpired, FilenameCollision, InsufficientQuota, CannotSynchronize, ExcludedFromSync, DeletionRejected, VersionConflict, NotPermitted, Unsupported, Cancelled, DirectoryNotEmpty.
- Error userInfo keys: `OCFPErrorItemKey` (item dict), `NSLocalizedDescriptionKey`.
- `NS_OPTIONS OCFPCapability`: Read=1, Write=2, Rename=4, Reparent=8, Delete=16, AddSubItems=32, Enumerate=64, Evict=128.
- `NS_ENUM OCFPContentPolicy`: Inherited=0, Lazy=1, LazyEvictOnRemoteUpdate=2, EagerKeep=3.
- Item dict keys (plist values): `id`, `parentId`, `filename`, `isDir`, `size`, `mtime` (epoch s), `contentVersion` (NSData), `metadataVersion` (NSData), `capabilities`, `shared`, `contentPolicy`, `pinned`.
- Container ids = raw values of `NSFileProviderRootContainerItemIdentifier` and `NSFileProviderWorkingSetContainerItemIdentifier`.
- `NSFileProviderItemFields` and create/modify/delete options cross as raw `NSUInteger`; `fptypes.h` mirrors the constants and `xpcbackendadapter_mac.mm` `static_assert`s each mirror against the SDK.

### `Shared/OCFileProviderProtocol.h`
`@protocol OCFPBackendProtocol` (app exports):
- `helloWithProtocolVersion:(NSInteger) domainIdentifier:(NSString*) reply:^(BOOL ok, NSInteger appProtocolVersion, NSString *appVersion, NSError*)` (appProtocolVersion added by the W3-C rulings)
- `itemForIdentifier: reply:^(NSDictionary *item, NSError*)`
- `enumerateItemsInContainer: page:(NSData* _Nullable) reply:^(NSArray<NSDictionary*> *items, NSData *nextPage, NSError*)`
- `currentSyncAnchorForContainer: reply:^(NSData *anchor, NSError*)`
- `enumerateChangesInContainer: fromAnchor:(NSData*) limit:(NSInteger) reply:^(NSArray *updated, NSArray<NSString*> *deletedIdentifiers, NSData *newAnchor, BOOL moreComing, NSError*)`
- `fetchContentsForIdentifier: requestedVersion:(NSData* _Nullable) destination:(NSFileHandle*) transferId:(NSString*) reply:^(NSDictionary *item, NSError*)`
- `createItemFromTemplate:(NSDictionary*) fields:(NSUInteger) contents:(NSFileHandle* _Nullable) options:(NSUInteger) transferId: reply:^(NSDictionary *item, NSUInteger remainingFields, BOOL shouldFetchContent, NSError*)`
- `modifyItem:(NSDictionary*) baseVersion:(NSDictionary*) changedFields:(NSUInteger) contents: options: transferId: reply:` (same reply as create)
- `deleteItemWithIdentifier: baseVersion:(NSDictionary*) options:(NSUInteger) reply:^(NSError*)`
- `cancelTransfer:(NSString*)`
- `materializedItemsChanged:(NSArray<NSString*>*) isLastBatch:(BOOL) reply:^(void)`
- `performActionWithIdentifier: onItemsWithIdentifiers: reply:^(NSError*)`

`baseVersion` dict keys: `contentVersion`, `metadataVersion`.

`@protocol OCFPExtensionProtocol` (extension exports): `transferProgressForTransferId: completed:(int64_t) total:(int64_t)`, `terminateWithReason:`, `pingWithReply:^(void)`.

### C++ (`namespace OCC::FileProvider`)
- **`fptypes.h`**: `struct Item { QString id, parentId, name; bool isDir; qint64 size, mtime; QByteArray contentVersion, metadataVersion; Capabilities caps; bool shared; ContentPolicy policy; bool pinned; }`; `enum class ErrorCode` mirroring `OCFPErrorCode` with `None=0`; `struct Error { ErrorCode code; QString message; std::optional<Item> item; explicit operator bool() const; }`; `rootContainerId()`, `workingSetId()`; field and option bit constants.
- **`backendservice.h`**: `class BackendService`, one pure virtual per protocol method. Completion `std::function` is the last argument, invoked exactly once, on the main thread, may be invoked synchronously. Descriptor args are `int fd`; callee owns and must close it (adapter passes a `dup()`). Pages and anchors are `QByteArray`. `createItem`/`modifyItem` completion: `(Error, Item, quint64 remainingFields, bool shouldFetchContent)`.
- **`spaceservice.h`**: `class SpaceService : public QObject, public BackendService` adding `virtual void start(std::function<void(Error, Item rootItem)>)`, `virtual void requestScan()`, `virtual void setHostState(Vfs::HostState)`, `virtual QString spaceId() const`. Its `hello` is unused. `using SpaceServiceFactory = std::function<SpaceService*(Account*, const SpaceRow&, ItemStore*, FileProviderHost*, QObject *parent)>`.
- **`fileproviderhost.h`**: `class FileProviderHost : public QObject`, one per domain; completions exactly-once on main thread. `addDomain(displayName, cb(QString error))`; `removeDomain(RemovalMode{RemoveAll, PreserveDirtyUserData}, cb(QString error, QString preservedPath))`; `domainRootPath(cb(QString path, QString error))`; `connectBackend(BackendService*)` (dials now, re-dials on bell or invalidation); `signalEnumerator(const QString &containerId)`; `evictItem(id, cb(Error))`; `requestDownload(id)`; `disconnectDomain(const QString &reason, bool temporary)`; `reconnectDomain()`; `signalErrorResolved(ErrorCode)`; `reportTransferProgress(transferId, completed, total)`; `requestExtensionTermination(reason)`; signals `backendConnected()`, `backendDisconnected()`. Free function `FileProviderHost *createFileProviderHost(const QString &domainId, QObject *parent)`.
- **`itemstore.h`**: schema as plan §2.3; structs `StoredItem`, `SpaceRow`, `ChangeBatch{bool expired; QList<StoredItem> updated; QStringList deletedIds; QByteArray newAnchor; bool moreComing;}`. Lifecycle `open(path)`, `close()`, `isFresh()`, `storeUuid()`; `class Transaction` (RAII; `commit()`, rollback in dtor). Reads `item(id, includeDeleted=false)`, `children(parentId, offset, limit)`, `childByName(parentId, name)`, `workingSet(offset, limit)`. Writes `upsert(StoredItem)` (new `change_seq` only when a wire-visible field changed; returns seq or 0), `tombstone(id)`, `tombstoneSubtree(id)`, `setChildrenEtag(id, etag)`, `setMaterialized(const QSet<QString>&)` (replace-all), `setPin(id, PinState)` (bumps `meta_rev` and seq). Anchors/queries `currentAnchor()`, `changesSince(anchor, containerId, limit)`, `relativePath(id)`, `spaceIdFor(id)`, `subtreeAvailability(id)`, `materializedDescendants(id)`. Spaces `upsertSpace`/`removeSpace`/`space(id)`/`spaces()`. Maintenance `pruneTombstones(belowSeq)`.
- **`domaincontroller.h`** (published in Wave 2): `static DomainController *forAccount(Account*)`; `attachSpace(const VfsSetupParams&, std::function<void(QString error, QString filesystemRoot)>)`; `detachSpace(spaceId)`; `removeSpace(spaceId, std::function<void()>)`; `static void setSpaceServiceFactory(SpaceServiceFactory)`.

### Other bindings
- Domain identifier: account UUID without braces.
- Display name: `<account davDisplayName> – <url host>`, `/` and `:` replaced.
- Peer check: `setCodeSigningRequirement:` with team and identifier; skipped (warning logged) when `OC_FP_TEAM_ID` is empty (ad hoc).

## Waves

`[parallel-safe]` packages within a wave own disjoint files.

### Wave 0 — foundation (1 package)
**W0 Foundation: mode, contracts, plugin skeleton, CMake.**
- Owns: `CMakeLists.txt`, `src/common/vfs.{h,cpp}`, `src/libsync/{putfilejob.h, propagateremotemove.h, propagateremotedelete.h}`, `src/plugins/vfs/mac/CMakeLists.txt`, `src/plugins/vfs/mac/test/CMakeLists.txt`, `src/plugins/vfs/mac/{fptypes.h, backendservice.h, spaceservice.h, fileproviderhost.h, itemstore.h, vfs_mac.h, vfs_mac.cpp, vfs_mac_plugin_factory.cpp}`, `src/plugins/vfs/mac/test/testvfsmac.cpp`, `shell_integration/MacOSX/OwnCloudFileProvider/Shared/{OCFileProviderProtocol.h, OCFileProviderKeys.h}`.
- Read: plan §2.3, §2.4, §3.3, §3.4; recon-core "Vfs interface and plugin loading"; `src/plugins/vfs/win/CMakeLists.txt`, `vfs_off.{h,cpp}`.
- Publish: everything in Contracts, verbatim names.
- Planned source list (EXISTS-filtered): `vfs_mac.cpp itemstore.cpp remotelisting.cpp transfermanager.cpp conflictpolicy.cpp spacebackend.cpp remotechangescanner.cpp domaincontroller.cpp fileproviderhost_loopback.cpp fileproviderhost_factory.cpp fileproviderhost_mac.mm xpcbackendadapter_mac.mm`. Planned tests: `VfsMac ItemStore RemoteListing TransferManager ConflictPolicy RemoteChangeScanner SpaceBackend DomainController XpcAdapter FpIntegration`.
- Skeleton: `usesSyncEngine()` false; engine-facing virtuals stubbed as `vfs_off`; `startImpl`: if `OWNCLOUD_FILEPROVIDER_TEST_ROOT` set, mkpath `<root>/<accountUuid>/<folderDisplayName>/`, set `filesystemRoot()`, emit `started()`; else emit `error("File Provider backend not available in this build")`.
- Exit: BUILD, TEST, OFF green; `ls $WT/build-fp/bin/owncloud.app/Contents/PlugIns | grep ownCloud_vfs_macfileprovider`; `clang -fsyntax-only -x objective-c` on both Shared headers.
- Test-engineer: plugin loads via `VfsPluginManager`; mode string round trip; `preferredVfsModeForNewFolders()` = Mac while `bestAvailableVfsMode()` = Off on macOS; `wipeDehydratedVirtualFiles` no-op; skeleton `started()`/`error()`.

### Wave 1 — building blocks (5 parallel, after W0)
**W1-B Folder/FolderMan tolerance.** Owns `src/gui/folder.{h,cpp}`, `src/gui/folderman.{h,cpp}`, `src/gui/socketapi/socketapi.cpp`, `src/gui/foldermanagement/*`, `test/testfoldermanfileprovider.cpp`, `test/CMakeLists.txt`. Read plan §2.4, §3.4, §4.8; recon-core "Folder / FolderMan", Traps 1–5. Do: `canSync()` false when `!_vfs->usesSyncEngine()`; `startVfs` fills new params, `started` for this mode only sets `_vfsIsReady` + `setSyncState(Success)`; `Folder::userVisiblePath()`, `shortGuiLocalPath()` uses it; refuse-guard in `setVirtualFilesEnabled`/`changeVfsMode`; `wipeForRemoval` deletes the stub dir only if under `<configPath>/fileprovider/`; `addFolderFromScratch` decides mode first via `preferredVfsModeForNewFolders()`, sets stub path, skips `setupFavLink`; `addFoldersFromConfigByAccount` re-creates stub, never dead-folders this mode; `loadSpacesAndCreateFolders`/`onSpacesAdded` (`:477`): account mode = "any existing folder of this account is mac mode", skip sync-root prep and path search for it; `addFolderFromGui` skips `updateSelectiveSyncExclusions`; `connectFolder`/disconnect skip SocketApi hook-ups. Also grep every GUI use of `folder->path()` that should show the user-visible path (known: `accountfolderscontroller.cpp:238, :306` — those are W2-D's file; report others). Exit: BUILD, TEST, OFF; `TEST -R FolderManFileProvider`. Test-engineer (with `OWNCLOUD_FILEPROVIDER_TEST_ROOT`): never enqueued, no watcher, no socket registration; definition save/reload keeps mode + stub path; missing stub at load re-created and settings entry survives; removal deletes stub + journal; `setVirtualFilesEnabled` on classic never yields mac; classic behaviour unchanged.

**W1-C ItemStore.** Owns `src/plugins/vfs/mac/itemstore.cpp` (+ `itemstore.h` private members only), `src/plugins/vfs/mac/test/testitemstore.cpp`. Read plan §2.3, §6 row 1; recon-core "SQLite"; `test/testownsql.cpp`. Exit `TEST -R ItemStore`. Test-engineer: strictly increasing seq; no-change upsert takes no seq; `changesSince` paging + `moreComing`; move = one update; tombstone + subtree tombstone; foreign/pruned anchor → `expired`; `relativePath`; `isFresh()` after file deletion; rollback on destroyed `Transaction`; `setMaterialized` replace-all; `subtreeAvailability`.

**W1-D Extension project, packaging, dev signing.** Owns `shell_integration/MacOSX/CMakeLists.txt`, `shell_integration/MacOSX/OwnCloudFileProvider/**` except `Shared/`, `admin/osx/{owncloud.entitlements.in, sign_dev.sh, install_dev.sh, setup_dev_branding.sh}`, `cmake/modules/OCMacDevSign.cmake`. Read plan §2.8, §3.2, §5, §11; recon-macos "Build and packaging", Traps 5–9, 13–14. Do: Xcode project (Swift 5 mode, synchronised groups, shared scheme `FileProviderExtTests`); minimal compiling extension (principal class, every required method fails cleanly; Info.plist per plan §2.8); `mac_fileprovider` target with own `SYMROOT`, passing `OC_APPLICATION_NAME`, `OC_APPLICATION_REV_DOMAIN`, `OC_SOCKETAPI_TEAM_IDENTIFIER_PREFIX`, `MACOSX_DEPLOYMENT_TARGET`, `ARCHS` (when set), `MARKETING_VERSION`, `CURRENT_PROJECT_VERSION`, `DEVELOPMENT_TEAM`, `CODE_SIGN_IDENTITY=-`, `CODE_SIGN_ENTITLEMENTS=<configured file>`; copy to `Contents/PlugIns/FileProviderExt.appex`; `mac_sign_dev` (not ALL): inside-out, no `--deep`, no hardened runtime, re-applies Finder Sync's entitlements; `setup_dev_branding.sh <rev-domain>` writes `branding/OEM.cmake` (name "ownCloud Dev", shortname `ownCloudDev`, executable `owncloud-dev`) + theme symlink. Exit: BUILD, OFF; `xcodebuild test -project .../OwnCloudFileProvider.xcodeproj -scheme FileProviderExtTests -destination 'platform=macOS' CODE_SIGN_IDENTITY=- SYMROOT=$WT/build-fp/fp-xctest`; `OC_BUILD_TARGET=mac_sign_dev` then `codesign --verify --strict` on appex + app and `codesign -d --entitlements :-` shows the group on both; run `setup_dev_branding.sh` in a scratch copy and confirm a configure succeeds (checks plan §11.1's icon claim). Do not launch the app or run pluginkit. Test-engineer: shell test checking bundle id, `NSExtensionPointIdentifier`, document group and entitlements of the built appex for empty and dummy team prefix.

**W1-E Remote listing, download transfers, FakeAM.** Owns `src/plugins/vfs/mac/{remotelisting.*, transfermanager.*}`, tests `testremotelisting.cpp`, `testtransfermanager.cpp`, `test/testutils/syncenginetestutils.{h,cpp}`. Read plan §3.1, §4.4; recon-macos "Network layer", Traps 1–4; `vfs_win.cpp:223-280`, `:420-507`. Publish: `struct RemoteItem { QString id, name, etag; QByteArray checksumHeader; RemotePermissions perms; qint64 size, mtime; bool isDir, shared; }`; `RemoteListingJob(Account*, QUrl davUrl, QString relPath, PropfindJob::Depth, parent)` signal `finished(Error, RemoteItem self, QList<RemoteItem> children)`; `TransferManager::download(Account*, QUrl davUrl, QString relPath, int fd, QString expectedEtag, QString transferId, cb(Error, etag, size, mtime, checksum))`, `cancel(transferId)`, signal `progress(transferId, done, total)`, concurrency cap 4, timeout; `FakeAM::setHonourIfMatch(bool)`. Exit `TEST -R "RemoteListing|TransferManager"` + full TEST (FakeAM change inert). Test-engineer: self entry parsed with id/etag; depth 0; href prefix stripping; 404 and 207 errors; bytes land in the fd; checksum mismatch → CannotSynchronize; 404 → NoSuchItem; cancel; timeout; cap; fd closed on every path.

**W1-F Host and XPC adapter.** Owns `src/plugins/vfs/mac/{fileproviderhost_mac.*, xpcbackendadapter_mac.*, fileproviderhost_loopback.*, fileproviderhost_factory.cpp}`, `src/plugins/vfs/mac/test/testxpcadapter.mm`. Read plan §2.2, §5; recon-macos "Objective-C++ conventions"; `src/plugins/vfs/win/callbacks.cpp:35-110`. Do: adapter with main-thread hop and `dup()`; `MacFileProviderHost`: domain add/remove/list, `getUserVisibleURL` → `getFileProviderServicesForItem` → `getFileProviderConnection`, Darwin-notification bell observer, re-dial with backoff, peer requirement, evict/request download/disconnect/reconnect/signalErrorResolved, `providerTranslocated` → readable setup error; loopback host records calls in a `QStringList`. Exit BUILD; `TEST -R XpcAdapter`. Test-engineer: over an anonymous listener every protocol method reaches a fake `BackendService` on the main thread and replies; item dict round trip; each `ErrorCode` → `NSError` with code and item; fd written by "app" readable by "extension"; reply after invalidation doesn't crash.

### Wave 2 — read path (5 parallel, after Wave 1)
> **Superseded by review round 2** (see "W0 contract decisions and review rulings", round 2): W2-E moved to Wave 3 as **W3-E**; W3-B became **W2-P** (probe static mode) and **W3-P** (probe full mode); a Live Gate L0 follows Wave 2. The composition there wins over the entries below.

- **W2-A SpaceBackend read path + scanner.** Owns `spacebackend.*`, `remotechangescanner.*`, `testspacebackend.cpp`, `testremotechangescanner.cpp`. Implements `SpaceService`; writes reply `NotPermitted`; read-only caps; listing withholds the second of two case/normalisation-clashing names; `itemVersion` per plan §2.3; page token = offset + store uuid. Exit `TEST -R "SpaceBackend|RemoteChangeScanner"`. Tests: plan §6 rows 2–3 (read half); unchanged root etag → exactly one PROPFIND; failed PROPFIND keeps `last_root_etag`.
- **W2-B DomainController + VfsMac.** Owns `domaincontroller.*`, `vfs_mac.*`, `testdomaincontroller.cpp`, `testvfsmac.cpp`. Registry + attach queueing; synthetic root; routing by `ItemStore::spaceIdFor`; hello/version/terminate; unique `folder_name`; fresh-store recovery; `removeSpace` (last → `removeDomain(PreserveDirtyUserData)` + delete `items.db`); `spaceChanged` → `requestScan`; `VfsMac` uses `createFileProviderHost`; no factory set → `startImpl` errors. Exit `TEST -R "DomainController|VfsMac"` + full TEST. Tests: plan §6 row 4 except signed-out/paused; stop-then-unregister order; two Spaces same display name; attach while `addDomain` in flight.
- **W2-C Extension read path (Swift).** Owns `OwnCloudFileProvider/{FileProviderExt,FileProviderExtTests}/**`. `Extension`, `Enumerator`, `Item`, `BackendConnection` (10 s wait, one bell), `ServiceSource` (peer check, both interfaces, hello), `Transfers` (download), `ErrorMapping`; writes error locally. Exit `xcodebuild test` + BUILD. Tests: plan §6 Swift row + error mapping table.
- **W2-D Opt-in UI.** Owns `src/gui/newaccountwizard/**`, `src/gui/folderwizard/**`, `src/gui/FoldersGui/accountfolderscontroller.cpp`, `src/gui/application.cpp` (+ `src/gui/newaccount*.cpp` if the root-dir requirement lives there). Availability = `preferredVfsModeForNewFolders() != Off`; default `SYNC_ALL` on macOS unless forced; choosing VFS disables local-folder picker and root-dir requirement; `showInFileManager(userVisiblePath())`; hide "choose what to sync" and VFS toggle for this mode. Exit BUILD, TEST, OFF.
- **W2-E Upload primitives** — *moved to Wave 3 as W3-E (review round 2).* Owns `transfermanager.*`, `conflictpolicy.*`, `testtransfermanager.cpp`, `testconflictpolicy.cpp`. Publish `TransferManager::upload(Account*, davUrl, relPath, int fd, qint64 mtime, optional<QString> ifMatchEtag, transferId, cb(Error, etag, fileId, httpStatus))`, `conflictFileName(name)` (via `Utility::makeConflictFileName`), `isExcludedName(name)`, pure decision functions for plan §4.7. Exit `TEST -R "TransferManager|ConflictPolicy"`. Tests: If-Match only when given; 412/404/409/507 mapped; `X-OC-Mtime` sent; decision table rows.

### Wave 3 — wiring + live tooling (3 parallel)
> **Superseded by review round 2**: Wave 3 is W3-A, W3-C, W3-E and W3-P (see "W0 contract decisions and review rulings", round 2).

- **W3-A Wiring + in-process e2e.** Owns `src/plugins/vfs/mac/*` fix-ups, `testfpintegration.cpp`. Default factory creating `SpaceBackend`; transfer progress → host. Exit `TEST -R FpIntegration`, full TEST, OFF. Test: FolderMan adds mac folder → root list → Space list → `fetchContents` → remote change → `enumerateChanges` → remove folder → domain removed.
- **W3-B Probe tool + live scripts** — *replaced by W2-P (static mode) and W3-P (full mode) (review round 2).* Owns `test/fileprovider/**`. `owncloud-fpprobe` (BUILD_TESTING && BUILD_FILE_PROVIDER, in `Contents/MacOS`, signed by `sign_dev.sh` with `--identifier <rev-domain>`); `live_gate_l1.sh` asserting on `~/Library/CloudStorage` and `log stream`. Exit BUILD + `--dry-run`.
- **W3-C Extension write path (Swift).** Owns `FileProviderExt/**`, `FileProviderExtTests/**`. Forward create/modify/delete with handles, options, fields; caps from dict; `NSExtensionFileProviderSupportsFailingUploadOnConflict`. Exit `xcodebuild test`.

### Live Gate L1 (needs certificate)
In the main checkout: `admin/osx/setup_dev_branding.sh cloud.buonaccorsi.owncloud`; `$D/oc-build.sh <root> <root>/build-dev -DBUILD_FILE_PROVIDER=ON -DSOCKETAPI_TEAM_IDENTIFIER_PREFIX=<TEAMID>. -DOC_CODESIGN_IDENTITY="Apple Development: …"`; `OC_BUILD_TARGET=mac_sign_dev`; `install_dev.sh`; `test/fileprovider/live_gate_l1.sh`. Record answers to plan Phase 0 questions (also once with identity `-`). Architect decides transport/fixes. Must pass before Wave 5.

### Wave 4 — writes + lifecycle (5 parallel, after Wave 3)
- **W4-A Backend writes.** `spacebackend.*`, `testspacebackend.cpp`. Every row of plan §4.5/§4.7; real caps from `perms`; own upload produces no change events.
- **W4-B Status + lifecycle.** `domaincontroller.*`, `vfs_mac.*`, `src/gui/folder.{h,cpp}`, `testdomaincontroller.cpp`, `test/testfoldermanfileprovider.cpp`. `Folder` pushes `setHostState`, maps `backendStateChanged` to sync state; pause; signed-out → `NotAuthenticated` + disconnect; `aboutToQuit` disconnect; reconnect + `signalErrorResolved`. Tests: plan §4.8 rows vs loopback call logs.
- **W4-C TUS extraction.** `src/libsync/tusuploadjob.*`, `propagateuploadtus.*`, `src/libsync/CMakeLists.txt`, `test/testtusuploadjob.cpp` (report needed `test/CMakeLists.txt`/FakeAM changes). Existing upload tests unchanged.
- **W4-D Extension pinning (Swift).** `CustomActions`, `Decorations`, Info.plist actions/decorations, `materializedItemsDidChange` batching, content policy from dict.
- **W4-E Mode switching by remove-and-add.** `src/gui/folderman.{h,cpp}`, `accountfolderscontroller.cpp`. Off → FP keeps local files, requires idle folder; FP → Off creates classic folder at chosen path.

### Wave 5 (4 parallel, after Wave 4 and L1)
- **W5-A** Backend pinning, materialised tracking, safety re-list (`spacebackend.*`, `domaincontroller.*`, `vfs_mac.*`, `remotechangescanner.*` + tests; existing ItemStore API only).
- **W5-B** TUS + resume in transfers (`transfermanager.*`, `itemstore.*` schema v2 `uploads` + tests: v1→v2 migration, resume after drop and reopen, small files still PUT).
- **W5-C** CI + CMake tidy (`.github/workflows/conan-build.yml`, explicit lists in the mac CMake files).
- **W5-D** Docs + changelog (`docs/**` dev-build guide, `changelog/unreleased/*`).

### Live Gate L2 + delivery (needs certificate)
Rebuild `build-dev`, sign, install. Scripted matrix with the probe: list, read, create, edit, rename, move, delete, conflict, remote change, evict, pin, quit/relaunch, remove domain. Then the user logs in to local oCIS in `/Applications/owncloud-dev.app`.

## Risks
1. Service-route XPC, the bell, or ad hoc group entitlements may not work; learned only at L1. Transport isolated in four files; loopback proves everything above it.
2. Hand-written `project.pbxproj` (objectVersion 77, synchronised groups, test target compiling extension sources without a host app) is the most fiddly artefact; accepted only when `xcodebuild build` + `test` pass from clean.
3. Stub path: any GUI site showing `folder->path()` shows the stub (known: `accountfolderscontroller.cpp:238, :306`).
4. `fpprobe` identity: unknown whether `fileproviderd` accepts a second executable in the bundle as the provider's app. Fallback: real app + one manual login.
5. Stock-identity collision (see hard rule above).
6. All backend work on the GUI thread (plan risk 4); measured at L2.
7. Orphaned domains not auto-cleaned; dev guide documents manual removal.
8. EXISTS-filtered planned lists silently skip unplanned file names; implementers must report new file names.

## Deliberately not doing
Plan §9 in full (W5-E added package upload, download resume, mixed accounts, Busy progress display and orphan-domain cleanup there); release signing, notarisation, Craft, Sparkle, upstream RFC (plan §11.6); an "is anything unsynced?" query before FP → Off (removal uses `preserveDirtyUserData` and shows the preserved location); changing `bestAvailableVfsMode()`, `theme.cpp:182`, `discoveryphase.cpp`, `accountmanager.cpp`; moving the backend off the GUI thread; committing `branding/`; `BUILD_FILE_PROVIDER` ON by default.

## W0 contract decisions and review rulings

Binding like the Contracts. The headers in `src/plugins/vfs/mac/` and `Shared/` are the reference; this list is the summary.

### (a) Open points decided in W0
- `Vfs::BackendState` and `Vfs::HostState` are `enum class` (a plain `Error` enumerator would shadow `FileProvider::Error` inside `VfsMac`).
- `VfsSetupParams::folderId` is a `QByteArray` (as `FolderDefinition::id()`).
- `Vfs::filesystemRoot()` ends with `/` when set; empty before `start()`. The default returns `params().filesystemPath`.
- `ItemStore`: `open()` returns `Result<void, QString>`; reads are non-const; seq-returning writes return the new seq, 0 for no wire-visible change, -1 on a database error; `tombstoneSubtree`/`pruneTombstones` return counts (-1 on error); `relativePath` returns `std::optional<QString>` ("" = Space root); `subtreeAvailability` returns `Vfs::AvailabilityResult`; `children` ordered by name; `Transaction::commit()` is `[[nodiscard]] bool`.
- `ItemStore::upsert` writes only the server columns (space, parent, name, isDir, size, mtime, etag, checksum, perms, shared). An existing row keeps `childrenEtag`, `materialized`, `pin`, `metaRev` and gets `deleted` cleared. Wire-visible = server columns + pin + metaRev + deleted.
- `ItemVersion {contentVersion, metadataVersion}` is the C++ `baseVersion`. `hello` completes `(Error, bool ok, QString appVersion)`. Completions take `const &` args, `Error` first; `enumerateChanges` `limit` is `qint64`; `cancelTransfer` has no completion; `materializedItemsChanged` completes with `std::function<void()>`.
- `FileProviderHost::RemovalMode` is an `enum class` with `Q_ENUM`. `connectBackend` doesn't own the backend; `nullptr` detaches.
- ObjC names: item keys `OCFPItem<Name>Key` (`OCFPItemIdKey`, `OCFPItemFilenameKey`, ...); `OCFPBaseVersionContentVersionKey`/`...MetadataVersionKey`; `OCFPRootContainerId`, `OCFPWorkingSetContainerId`; `OCFPServiceNameSuffix`, `OCFPBellNameSuffix` with `OCFPServiceName()`/`OCFPBellName()`; enum cases `OCFPErrorCode<Name>`, `OCFPCapability<SDK name>`, `OCFPContentPolicy<Name>`. `fetchContents` `requestedVersion` = a content version, nil/empty = current.
- `VfsMac` skeleton: `setPinState` returns false, `pinState` returns none, `availability` returns `NoSuchItem`, `setHostState` only stores the state.
- `using namespace OCC` makes `Capabilities` ambiguous (`OCC::Capabilities` is the server's): write `FileProvider::Capabilities`.

### (b) Review round 1 rulings
1. **Routing** (doc in `spaceservice.h`, repeated in `backendservice.h`). DomainController answers itself: `hello`; item/enumerateItems of `rootContainerId()` (synthetic root); `enumerateItems(workingSetId())`; `currentSyncAnchor` and `enumerateChanges` for any container; `materializedItemsChanged`; ids unknown to the store → `NoSuchItem`; `createItem` under the root container → `NotPermitted`; `modifyItem` to a parent in another Space → `CannotSynchronize`. Routed via `ItemStore::spaceIdFor`: item, enumerateItems(item id), fetchContents, modifyItem, deleteItem by item id; createItem by template `parentId`; performAction grouped by Space, one call each, first error wins; `cancelTransfer` to every SpaceService (unknown id = no-op). In `SpaceService`, `hello`/`currentSyncAnchor`/`enumerateChanges`/`materializedItemsChanged` are `final` with inline bodies replying `Unsupported` ("never routed").
2. **`itemconversion.{h,cpp}`** is the single conversion (`versionOf`, `toItem(stored, writable)`, `rootContainerItem(displayName)`); W2 packages must not write their own. Files: content = checksum else etag, metadata = `etag:metaRev`. Directories: `d` / `d:metaRev`. Caps from perms per plan §2.3 (W→writing for files, D, N, V, C/K→adding sub-items for directories); Space roots: reading + enumerating (+ adding sub-items when writable and C/K); not writable: reading (+ enumerating for directories); files always evictable. Pin `AlwaysLocal` → `EagerKeep` + pinned. Pinned by `ItemConversionTest`.
3. **Store:** a directory's etag-only change is not wire-visible (stored, returns 0). `setMaterialized` stays store-wide replace-all, called only by DomainController after accumulating batches until `isLastBatch`. `changesSince(anchor, limit)` covers the working set only.
4. **Changes:** `enumerateChanges(workingSetId())` is served from the store; any other container replies `SyncAnchorExpired`; `currentSyncAnchor` returns the store anchor for every container; the backend calls `signalEnumerator(workingSetId())` only.
5. **SpaceService** adds signals `stateChanged(Vfs::BackendState, QString message)` and `scanFinished(Error)` (None on success, `NotAuthenticated` on 401), and `stop()`: abort all jobs/transfers, complete every pending completion exactly once with `ServerUnreachable`, emit nothing afterwards, idempotent, stays destructible. `Item` and `Error` are `Q_DECLARE_METATYPE`d.
6. **Capabilities/policy** use the SDK raw values (`NSFileProviderItemCapabilities` names: AllowsReading, AllowsWriting, AllowsReparenting, AllowsRenaming, AllowsTrashing and AllowsExcludingFromSync (never set), AllowsDeleting, AllowsEvicting, AllowsAddingSubItems = AllowsWriting, AllowsContentEnumerating = AllowsReading; `NSFileProviderContentPolicy` 0–3), mirrored in `fptypes.h`; `xpcbackendadapter_mac.mm` `static_assert`s them (cast enum operands to avoid `-Wenum-compare`). `ItemField::TypeAndCreator` added. `remainingFields` is always 0: lastUsedDate, tagData, favoriteRank, creationDate, fileSystemFlags, extendedAttributes, typeAndCreator are accepted and discarded; contentModificationDate alone goes to mtime without a server call; `shouldFetchContent` is false except when a 412 conflict reply returns the server's item (plan §4.7 row 1), or when the post-upload depth-0 PROPFIND etag differs from the PUT's returned etag (ruling 13).
7. **Threading:** everything behind the XPC adapter runs on the main thread; the adapter is the only place that hops threads. `ItemStore` is main-thread only (NOMUTEX).
8. **Paths:** `items.db` lives at `accountDataDir(uuid) + "items.db"`, where `accountDataDir()` (`fptypes.h`) = `<ConfigFile::configPath()>fileprovider/<uuid without braces>/`; the only place the plugin builds it, and ItemStore gets the path via `open()`. Folder stub = `accountDataDir(uuid) + folderId + "/"` (FolderMan repeats the formula; tests pin it).
9. **CMake:** `OC_DEVELOPMENT_TEAM` cache default is empty; `OC_EFFECTIVE_DEVELOPMENT_TEAM` (normal variable, every configure) = `OC_DEVELOPMENT_TEAM` if set, else `SOCKETAPI_TEAM_IDENTIFIER_PREFIX` minus its trailing dot; `OC_FP_TEAM_ID` uses it; warning when `OC_CODESIGN_IDENTITY` isn't `-` and the effective team is empty.
10. **`FileProviderHost::domainRootPath`** completes error-first: `(QString error, QString path)`.

### (c) Review round 2 rulings
11. **`SpaceService::writable()`** (virtual, non-final, default `false`). Every `toItem` call for an item of Space S passes `S->writable()`; DomainController looks up the owning Space per item for working-set and change replies. Nobody passes a literal. A Space with no attached service (rows not yet tombstoned): pass `false`. W4-A overrides it to `true`.
12. **Space root row** (doc in `itemstore.h` and `spaceservice.h`): `name == SpaceRow::folderName`, `parentId == rootContainerId()`, both set by `SpaceService::start()` from the `SpaceRow` it was constructed with; the server's name for the root is never stored. Scanner and listing code treat the root's self entry as "update etag, perms and children_etag only", building the upsert from the existing row, not from the `RemoteItem`. DomainController owns `folderName` uniqueness and writes the `SpaceRow` before constructing the service.
13. **After writes** (doc in `spaceservice.h`, for W4-A): after every successful content upload or MKCOL, SpaceBackend runs a depth-0 `RemoteListingJob` on the item and upserts the server's row; the reply item is `toItem` of that row (same `contentVersion` a later scan computes). PROPFIND etag ≠ PUT's returned etag (concurrent remote change) → reply with the server's row and `shouldFetchContent = true`. PROPFIND fails → reply with an item built from the PUT headers, empty checksum. The upload primitive (W3-E) sends `OC-Checksum` with the account's preferred upload checksum type for integrity only; its completion stays `cb(Error, etag, fileId, httpStatus)`.

### (d) W1-C review rulings
14. **Keyset paging on id.** `ItemStore::children(parentId, afterId, limit)` and `workingSet(afterId, limit)` return the live rows with `id > afterId` in id order (empty `afterId` = first page); the offset overloads are gone. Index `(parent_id, id)` added; `(parent_id, name)` stays for `childByName`. `ItemStore::currentSeq() const` returns the last change_seq taken. Page token = `encodePageToken(storeUuid, startSeq, lastId)` / `decodePageToken(...)` in `fptypes.h` (`"<uuid>|<startSeq>|<lastId>"`); a token `decodePageToken` rejects, or with a foreign uuid, is answered `PageExpired`. `startSeq` is `currentSeq()` when the first page is served; when serving the last page, if `currentSeq() != startSeq`, the server of that page calls `host->signalEnumerator(workingSetId())`. Rows deleted mid-enumeration are absent and reported by the change feed. This replaces "page token = offset + store uuid" in the W2-A entry.
15. **Directories:** for `is_dir` rows the wire-visible comparison ignores etag, size and mtime (values still stored); a new seq only for a change in name, parent_id, perms, shared, type, deleted, pin or meta_rev. `toItem` sends size 0 for directories and the stored mtime best-effort; directory size/mtime never trigger an update.
16. **`ItemStore::open()`:** a schema_version newer than supported, or an unreadable meta row (missing row or columns, empty uuid, version < 1) → close, delete the db file plus `-wal` and `-shm`, recreate fresh (`isFresh()`, new `store_uuid`), as on the quick-check path. An older version is migrated in place (hook only; none exist yet). Any other failure (I/O, locked, cannot create the directory) returns the error and deletes nothing.
17. **Failed write inside a `Transaction`:** the transaction is marked failed; every further write is refused (-1 / false) until it ends; `commit()` issues ROLLBACK and returns false, so nothing of it persists and `next_seq` is unchanged. Tombstoning takes a seq only for rows actually tombstoned (`tombstoneSubtree` still walks through existing tombstones; `removeSpace` likewise).

### Wave 2/3 composition (review round 2; replaces the Wave 2 and Wave 3 lists above)

**Wave 2** (5 parallel, then Live Gate L0):
- **W2-A SpaceBackend read path + scanner**: `spacebackend.*`, `remotechangescanner.*` + tests; rulings 11 and 12; test: the root row's name and parent are unchanged after a scan.
- **W2-B DomainController + VfsMac**: `domaincontroller.*`, `vfs_mac.*` + tests; routing rule, `spaceStateChanged`, `writable()` lookup, `folderName` ownership.
- **W2-C Extension read path (Swift)**: `FileProviderExt/**`, `FileProviderExtTests/**`.
- **W2-D Opt-in UI**: wizard dirs, `accountfolderscontroller.cpp`, `application.cpp`.
- **W2-P Probe static mode**: `test/fileprovider/**`, `admin/osx/sign_dev.sh`, `admin/osx/install_dev.sh`. `owncloud-fpprobe --static` uses `createFileProviderHost` + a built-in `BackendService` serving two items and one small file, no DomainController; placed in `Contents/MacOS`, signed with `--identifier <rev-domain>` and the app entitlements; ships `live_gate_l0.sh`. Worktree exit: BUILD + `live_gate_l0.sh --dry-run`, no launch.

**Live Gate L0** (after the Wave 2 merge, from the branded `build-dev`, team `CXRPKP22Y7`): domain add, dial, bell, hello both ways, `ls`, `cat`, domain remove.

**Wave 3** (4 parallel, then L1):
- **W3-A Wiring + FpIntegration**: all `src/plugins/vfs/mac/*.{h,cpp,mm}` except `transfermanager.*` and `conflictpolicy.*`, + `testfpintegration.cpp`; absorbs the L0 transport fixes.
- **W3-C Extension write path (Swift)**.
- **W3-E Upload primitives**: `transfermanager.*`, `conflictpolicy.*` + tests; completion per ruling 13.
- **W3-P Probe full mode**: `test/fileprovider/**`; real DomainController + SpaceBackend against FakeAM, sets the space-service factory itself; ships `live_gate_l1.sh`.

**W4-A test addition**: an upload followed by a scan yields zero change events.

## Wave 2 final briefs (architect, after the end-of-Wave-1 review) — supersede earlier Wave 2 text

Paths: `MAC` = `src/plugins/vfs/mac`, `EXT` = `shell_integration/MacOSX/OwnCloudFileProvider`.
Shorthand adds `XCT : xcodebuild test -project $WT/shell_integration/MacOSX/OwnCloudFileProvider/OwnCloudFileProvider.xcodeproj -scheme FileProviderExtTests -destination 'platform=macOS' CODE_SIGN_IDENTITY=- SYMROOT=$WT/build-fp/fp-xctest`.
Rules: the rulings above are binding; never launch a stock-identity app or run pluginkit in a worktree; report any new file name outside the planned lists.

### End-of-Wave-1 review findings (folded into the briefs)
1. W2-B must ship a default `OfflineSpaceService` so `FolderManFileProviderTest` stays green when the skeleton is replaced.
2. The XPC class whitelist lives only in `xpcbackendadapter_mac.mm:206-221`; W2-C creates `EXT/Shared/OCFileProviderInterfaces.h` with the same whitelist; W3-A switches the adapter to it.
3. `folderDisplayName` is not stable across launches; the Finder folder name is chosen once and persisted in `SpaceRow.folderName` (W2-B).
4. `OWNCLOUD_FILEPROVIDER_TEST_ROOT` is honoured by production builds; W2-B logs a warning when the loopback host is selected.
5. Pause has no backend effect yet (W4-B scope).

### W2-A SpaceBackend read path + scanner (starts after W1-E passes review)
Owns `MAC/spacebackend.{h,cpp}`, `MAC/remotechangescanner.{h,cpp}`, `MAC/test/testspacebackend.cpp`, `MAC/test/testremotechangescanner.cpp`. Read plan §2.3, §4.2–§4.4; `spaceservice.h`, `itemstore.h`, `itemconversion.h`, `fptypes.h`, `remotelisting.h`, `transfermanager.h`.
Contract: `class SpaceBackend : public SpaceService`, ctor `(Account*, const SpaceRow&, ItemStore*, FileProviderHost*, QObject *parent)` matching `SpaceServiceFactory`; `writable()` stays false.
- `start()`: depth-0 listing of the Space root; upsert root row (`id` = self id, `parentId = rootContainerId()`, `name = SpaceRow.folderName`); write `rootItemId` back with `upsertSpace`; complete with `toItem(row, writable())`.
- Root self entry in any later listing/scan: build the upsert from the existing row, change `etag`/`perms` only (+ `setChildrenEtag`); never name or parent.
- `enumerateItems(container, page)`: first page = depth-1 listing, upsert children in one `Transaction`, tombstone children no longer listed, `setChildrenEtag`, then serve from the store with `children(parentId, afterId, limit)`; tokens only via `encodePageToken`/`decodePageToken` (foreign/undecodable → `PageExpired`); last page: if `currentSeq() != startSeq` → `host->signalEnumerator(workingSetId())`; later pages no network.
- Name clashes: withhold the second of two names clashing case-insensitively or under NFC; log; keep per-Space `withheldNames()` for W4-B.
- `itemForIdentifier`: from the store; no network if the row exists.
- `fetchContents`: `TransferManager::download` with empty `expectedEtag`; returned etag == stored → leave row (never store the transmission checksum); else depth-0 `RemoteListingJob`, upsert, reply `toItem`; 404 → tombstone, `NoSuchItem`, signal working set; progress → `host->reportTransferProgress`; `cancelTransfer` → `TransferManager::cancel`.
- `createItem`/`modifyItem`/`deleteItem`/`performAction` → `NotPermitted`; close any descriptor passed in.
- Scanner (`requestScan()`): one at a time, a trigger during a scan queues exactly one follow-up; depth-1 on root, self etag == `last_root_etag` ends it; recurse only into listed dirs (`children_etag` not NULL) whose etag changed; apply all upserts first, then tombstone ids not seen in any listed directory, in one `Transaction`; set `last_root_etag` only after a fully successful pass; `signalEnumerator(workingSetId())` if any seq was taken; emit `scanFinished` and `stateChanged` (Busy→Idle; Offline/Error with message); `authenticationFailed` → `scanFinished(NotAuthenticated)`.
- `stop()`: `abortAll` listings and transfers; every pending completion `ServerUnreachable` exactly once; no emissions afterwards.
- `setHostState`: store; non-Online → new requests `ServerUnreachable` (`NotAuthenticated` for SignedOut) and scans suspended.
- Every bulk store write inside one `Transaction`.
Exit `TEST -R "SpaceBackend|RemoteChangeScanner"` + full TEST. Test-engineer (FakeAM, real ItemStore in temp dir, loopback host): unchanged root etag → exactly one PROPFIND; one PROPFIND per changed listed dir, unlisted not walked; remote add/edit/rename/move (one update)/delete; failed PROPFIND mid-scan keeps `last_root_etag` and committed rows; root name/parent unchanged after scan; download then scan = zero change events; tombstone-between-pages probe; 404 on fetch; clash withholding; `stop()` with listing+download in flight (exactly-once, fds closed); queued follow-up scan runs once.

### W2-B DomainController + VfsMac
Owns `MAC/domaincontroller.{h,cpp}`, `MAC/vfs_mac.{h,cpp}`, `MAC/CMakeLists.txt`, `MAC/test/CMakeLists.txt`, `MAC/test/testdomaincontroller.cpp`, `MAC/test/testvfsmac.cpp`, new `MAC/offlinespaceservice.{h,cpp}`. Read plan §2.5, §4.1, §4.8; routing rule in `spaceservice.h`/`backendservice.h`; `fileproviderhost.h` docs; `test/testfoldermanfileprovider.cpp` (must stay green).
Publish `domaincontroller.h`:
```cpp
class DomainController : public QObject, public BackendService {
    static DomainController *forAccount(Account *account);          // registry keyed by uuid
    void attachSpace(const VfsSetupParams &params, std::function<void(const QString &error, const QString &filesystemRoot)>);
    void detachSpace(const QString &spaceId);                        // Vfs::stop
    void removeSpace(const QString &spaceId, std::function<void()>); // Vfs::unregisterFolder
    void setHostState(const QString &spaceId, Vfs::HostState);
    static void setSpaceServiceFactory(SpaceServiceFactory);         // null => OfflineSpaceService
    static void setHostFactory(std::function<FileProviderHost*(const QString &domainId, QObject*)>); // null => createFileProviderHost
    ItemStore *store(); FileProviderHost *host();
Q_SIGNALS:
    void spaceStateChanged(const QString &spaceId, OCC::Vfs::BackendState, const QString &message);
};
```
- First attach: mkpath `accountDataDir(uuid)`; open `ItemStore` at `accountDataDir(uuid) + "items.db"`; `open()` error = attach error (never delete the db here); then strictly `addDomain(displayName)` → `domainRootPath` → `connectBackend(this)`. Display name `<davDisplayName> – <url host>` with `/` and `:` → `-`. Domain id = uuid without braces. Attaches arriving while in flight are queued and completed in order.
- `folderName` chosen once per `spaceId`: reuse an existing `SpaceRow.folderName` whatever `params.folderDisplayName` says; else sanitise (`/`,`:` → `-`, trim, empty → "Space") and make unique among the account's rows with " (2)", " (3)"…; write the `SpaceRow` before creating the service; `filesystemRoot` = `<domain root>/<folderName>/`.
- `isFresh()` store with an existing domain: re-create `SpaceRow`s as Spaces attach, then `signalEnumerator(workingSetId())` once.
- Routing exactly per the headers: `toItem(row, owningSpace->writable())`, false when no attached service; root listing = `toItem` of each attached Space's root row; working set and `changesSince` from the store with `fptypes.h` tokens and the `startSeq` last-page rule; `enumerateChanges` for non-working-set → `SyncAnchorExpired`; `materializedItemsChanged` accumulate, `setMaterialized` on `isLastBatch`.
- `hello`: version mismatch → ok=false + `host->requestExtensionTermination`; `domainIdentifier` mismatch → error.
- `OfflineSpaceService` (default while no factory, until W3-A): `start()` succeeds with a non-persisted root `Item` (`id = "offline:" + spaceId`, name = `folderName`); every other call `ServerUnreachable`; writes nothing.
- Lifetime: survives its last `detachSpace`; destroyed only by the last `removeSpace` or at `aboutToQuit` (`stop()` every service, `disconnectDomain(reason, true)`, `connectBackend(nullptr)`, close store).
- `removeSpace`: `stop()` + delete service; `ItemStore::removeSpace`; signal working set; if last `SpaceRow`: `removeDomain(PreserveDirtyUserData)` (log preserved path at warning), close store, delete `items.db`, `-wal`, `-shm`, drop from registry.
- Host signals are synchronous: never delete host/controller in a slot (deleteLater); `connectBackend(nullptr)`/`removeDomain` emit `backendDisconnected` synchronously.
- `SpacesManager::spaceChanged(space)` → `requestScan()` on the matching service; also once after a successful `start()` and on `backendConnected`.
- `setHostState`: forward; on transition back to Online → `host->reconnectDomain()` + `host->signalErrorResolved(ServerUnreachable)`.
- `VfsMac`: `startImpl` → `attachSpace` → `started()`/`error()`; `stop()` → `detachSpace`; `unregisterFolder()` → `removeSpace`; `setHostState` forwards; `spaceStateChanged` filtered by Space → `backendStateChanged`; `filesystemRoot()` empty before start; pin/availability stay stubs.
- Warn when `OWNCLOUD_FILEPROVIDER_TEST_ROOT` selects the loopback host.
- CMake: link `SQLite::SQLite3` to `vfs_plugin_mac_static`; add `offlinespaceservice.cpp` to planned sources.
Exit `TEST -R "DomainController|VfsMac|FolderManFileProvider"`, full TEST, OFF. Test-engineer (fake SpaceService; own fake host with deferred completions): every routing line (unknown id, create in root, cross-Space move, performAction grouping); attach order; two attaches during addDomain; addDomain failure fails queued attaches; two Spaces same display name; folderName stable across re-attach with changed display name; fresh-store recovery; stop-then-unregister; last removeSpace removes domain + db files; hello mismatch; working-set paging with a tombstone in between; non-working-set enumerateChanges → SyncAnchorExpired; materializedItemsChanged batches; aboutToQuit sequence; no deletion inside a host signal.

### W2-C Extension read path (Swift)
Owns `EXT/FileProviderExt/**`, `EXT/FileProviderExtTests/**`, new `EXT/Shared/OCFileProviderInterfaces.h`, and `EXT/OwnCloudFileProvider.xcodeproj/**` only if membership exceptions are needed. Read plan §2.2, §3.2, §4.2–§4.4, §6 Swift row; `EXT/Shared/*.h`; `MAC/xpcbackendadapter_mac.mm:200-225`; `MAC/fileproviderhost_mac.mm`.
Adding files: drop Swift into `FileProviderExt/` or `FileProviderExtTests/` (synchronised groups); non-Swift files need `membershipExceptions`; tests use extension types directly via the bridging header.
- `Shared/OCFileProviderInterfaces.h`: `NS_INLINE NSXPCInterface *OCFPBackendInterface(void)` and `OCFPExtensionInterface(void)` with exactly the adapter's `setClasses:` whitelist; import in the bridging header (don't touch `MAC/`).
- `ServiceSource.swift`: `NSFileProviderServicing`, one source for every item identifier named `OCFPServiceName(<own bundle id>)`; anonymous `NSXPCListener`; on accept: peer check from Info.plist `OCFPAppBundleIdentifier`/`OCFPTeamIdentifier` ("anchor apple generic and identifier … and certificate leaf[subject.OU] = …"), empty team → skip with warning; set both interfaces from the shared header; export the `OCFPExtensionProtocol` object; hand the connection to `BackendConnection`; `pingWithReply:` replies immediately and unconditionally, before any hello; `terminateWithReason:` logs and exits; `transferProgress…` → `Transfers`.
- `BackendConnection.swift` (actor): `withBackend { proxy in … }`; first use per connection sends `hello` (`OCFP_PROTOCOL_VERSION`, domain identifier), ok=false → `serverUnreachable` + drop; no connection → ring the bell (`OCFPBellName(<NSExtensionFileProviderDocumentGroup>)` via `notify_post`) at once and every 2 s up to 10 s, then `serverUnreachable`; clear on invalidation/interruption, fail in-flight calls with `serverUnreachable`; every proxy call via `remoteObjectProxyWithErrorHandler`.
- `Extension.swift`: `item(for:)`, `fetchContents`, `enumerator(for:)`; create/modify/delete error locally (W3-C); `materializedItemsDidChange` no-op; `invalidate()`; trash container enumerator finishes empty.
- `Enumerator.swift`: stateless; opaque `Data` pages; `enumerateChanges`; `currentSyncAnchor`; identifiers cross as `rawValue`.
- `Item.swift`: from `OCFileProviderKeys.h` keys; `capabilities`/`contentPolicy` by `rawValue:`; `documentSize = nil` for directories; `contentType` folder or by extension; `itemVersion` from the two blobs.
- `Transfers.swift`: temp file in `manager.temporaryDirectoryURL()`; write `FileHandle`; `Progress` per transfer id; `cancellationHandler` → `cancelTransfer`; close the handle before completing; only regular files are passed.
- `ErrorMapping.swift`: `OCFPErrorDomain` code → `NSFileProviderError`/Cocoa error, incl. item-carrying collision and rejected-deletion built from `OCFPErrorItemKey`.
Exit XCT green; BUILD green (appex in bundle); `admin/osx/test_dev_packaging.sh` passes. Test-engineer (mock `OCFPBackendProtocol`): item mapping incl. dir nil size, caps/policy pass-through, versions; enumerator pages and change batches incl. `moreComing` and `syncAnchorExpired`; no connection → ≥4 rings then `serverUnreachable`; connection arriving mid-wait resumes; hello once per connection, ok=false; ping needs no hello; `Progress` cancel → `cancelTransfer`; every `OCFPErrorCode` maps; shared interface header covers the protocol selectors.

### W2-D Opt-in UI
Owns `src/gui/newaccountwizard/**`, `src/gui/folderwizard/**`, `src/gui/FoldersGui/accountfolderscontroller.cpp`, `src/gui/application.cpp`, `src/gui/socketapi/socketapi.cpp`, and `src/gui/newaccount*.{h,cpp}` if the root-dir rule lives there (report which). Read plan §2.7, §3.4 GUI rows; recon-core "GUI gating"; `Folder::userVisiblePath()` doc.
- Wizard availability: `preferredVfsModeForNewFolders() != Vfs::Off`. Default `USE_VFS` only when that mode is `WindowsCfApi` or the theme forces VFS; macOS stays `SYNC_ALL`.
- Mode `MacFileProvider` + virtual files selected: disable local-folder picker; no sync-root requirement/validation; skip `pathSupportDetail`.
- Folder wizard: generalise the `WindowsCfApi` comparisons (`folderwizard.cpp:94`, `:133`, `folderwizardselectivesync.cpp:44`); no local-path page and no selective-sync page for this mode.
- `accountfolderscontroller.cpp`: `:204` exists(path()) and `:237-238` showInFileManager(path()) → `userVisiblePath()`; "Show in Finder" disabled while empty; `:224` pathSupportDetail skipped for this mode; "Choose what to sync" and the VFS toggle hidden for FP folders; `:126`, `:161` keep `bestAvailableVfsMode()` (Windows-only).
- `application.cpp:72-76`: log whether the mac plugin is available.
- `SocketApi::registerAccount`: don't broadcast `defaultSyncRoot` for an account whose folders are all FP folders.
Exit BUILD, TEST, OFF. Test-engineer (controller/model level, `OWNCLOUD_FILEPROVIDER_TEST_ROOT`): macOS default SYNC_ALL with plugin available; selecting VFS → useVfs with no root requirement; forced-VFS theme path; folder-wizard result has useVirtualFiles and no local path; option OFF identical to before.

### W2-P Probe (static) + Live Gate L0 script
Owns `test/fileprovider/**` (new), `test/CMakeLists.txt`, `admin/osx/sign_dev.sh`, `admin/osx/test_dev_packaging.sh`, `cmake/modules/OCMacDevSign.cmake`. Read plan Phase 0 questions (plan line 497); `MAC/fileproviderhost_mac.h` incl. `MacFileProviderHostSeam`; `MAC/backendservice.h`; `admin/osx/sign_dev.sh`.
- `owncloud-fpprobe`: only when `BUILD_TESTING AND BUILD_FILE_PROVIDER`; links `vfs_plugin_mac_static` (host only, doesn't load the plugin module); output `$<TARGET_FILE_DIR:owncloud>` (`Contents/MacOS`); `QCoreApplication`.
- `--static`: `createFileProviderHost("fpprobe-static")`, display name "Probe"; built-in `BackendService`: root has folder `probe` containing `hello.txt` (fixed bytes, constant versions), read-only caps, constant anchor, empty changes; `fetchContents` writes the bytes to the fd and reports progress.
- Stdout one line per event: `DOMAIN_ADDED`, `ROOT_PATH=<path>`, `CONNECTED`, `HELLO version=<n>`, `ENUMERATE container=<id>`, `FETCH id=<id>`, `DISCONNECTED`, `ERROR <text>`. `--remove` removes the domain and exits. SIGTERM → clean `connectBackend(nullptr)`.
- `sign_dev.sh`: sign the probe if present with `--identifier <rev-domain>` and `${OC_MAC_DEV_SIGN_ENTITLEMENTS_DIR}/app.entitlements`, before the app; keep the identity/peer-team mismatch failure; respect `include_guard` and the `CACHE INTERNAL` dir; script header says re-run `mac_sign_dev` after every build.
- `test/fileprovider/live_gate_l0.sh <app bundle>`: refuse bundle id `com.owncloud.desktopclient` or a bundle not under `/Applications`; per-step timeouts (background + kill); steps: (1) start `probe --static`, wait for `ROOT_PATH`; (2) `ls` root; (3) `ls` root/probe; (4) `cat hello.txt`, compare bytes; (5) confirm `HELLO`/`ENUMERATE`/`FETCH`; (6) kill probe, `ls` again (listed content still lists), `cat` of the downloaded file succeeds; (7) restart probe, wait ≤15 s for `CONNECTED`; (8) bell test: `pkill -f FileProviderExt`, `ls` an unlisted path, confirm `CONNECTED` follows without restarting the probe; (9) `--remove`, CloudStorage dir gone. Capture `log show --last 5m --predicate 'subsystem CONTAINS "fileprovider" OR process == "FileProviderExt"'`; record which service route connected and any TCC prompt text. `--dry-run` validates args and guard only.
- Extend `test_dev_packaging.sh`: probe present, identifier, entitlements.
Exit (worktree): BUILD and OFF green; `live_gate_l0.sh --dry-run`; `test_dev_packaging.sh` passes. Do not run the probe. Test-engineer: packaging checks only.

### Live Gate L0 (orchestrator, after W2-C and W2-P merge)
`admin/osx/setup_dev_branding.sh cloud.buonaccorsi.owncloud`; confirm `OEM.cmake` sets `WITHOUT_AUTO_UPDATER`; `$D/oc-build.sh <root> <root>/build-dev -DBUILD_FILE_PROVIDER=ON -DSOCKETAPI_TEAM_IDENTIFIER_PREFIX=CXRPKP22Y7. -DOC_CODESIGN_IDENTITY="Apple Development: Michael Buonaccorsi (9P88XTR362)"`; `OC_BUILD_TARGET=mac_sign_dev` same args; `admin/osx/install_dev.sh`; `test/fileprovider/live_gate_l0.sh /Applications/owncloud-dev.app`. Bring output + log capture to the architect (transport ruling, anchor-ordering question, Wave 3 briefs). A run with identity `-` is informational only (separate build dir).

## Live Gate L0 result and Wave 3 final briefs (architect, after L0)

### L0 result (2026-12-01, macOS 27.2.1, team CXRPKP22Y7): PASS 9/9
- Transport works: `getServiceWithName:itemIdentifier:` connected every time; ping, hello both ways, enumerate, fetch with fd passing, reconnect after restart, bell after killing the extension, domain removal. Peer code-signing requirement satisfied both ways.
- An app copied with ditto has an unregistered appex (FP -2001/-2014) until `lsregister -f -R` + `pluginkit -a`.
- Third-party providers start user-disabled (`_enabledByDefault=false`): addDomain/XPC/hello succeed but every sync job fails -2011 "Sync is not enabled" and ls/cat → ETIMEDOUT. The user enables the provider once in System Settings → General → Login Items & Extensions → File Providers (entry visible only while a domain exists; persists). No API to read userEnabled before addDomain; `NSFileProviderDomain.userEnabled` + `NSFileProviderDomainDidChange` after; `[FIFinderSyncController showExtensionManagementInterface]` opens the pane (Apple forums 812279). Provider name in Settings = .app file name.
- Plan risk 4 (secondary executable) is NOT real — closed.
- Anchor ordering: `currentSyncAnchor` arrived before `enumerateItems` for root and `probe` every time; L1 confirms with a moving anchor.

### Rulings
- Transport: keep the service route; drop the Unix-socket fallback from the plan; delete the URL fallback route (W3-H).
- `isRestricted = true` (W3-C); L1 confirms the dial still connects, else revert to false.
- Hello `ok=false`: the extension exits itself (W3-C); DomainController's requestExtensionTermination stays best-effort.
- L0 findings: registration at start, `domainUserEnabled` + change signal, probe/gate output, `install_dev.sh --register`, bundle names → W3-H. `Vfs::BackendState::DisabledByUser` and `Vfs::openProviderSettings()` declared by W3-H. DomainController reaction + GUI message with button → W4-B.
- Start now: W3-C, W3-E, W3-H. After W2-A merges: W3-A. After W2-A and W3-H merge: W3-P.

### W3-H Host hardening from L0
Owns `MAC/fileproviderhost.h`, `MAC/fileproviderhost_mac.{h,mm}`, `MAC/fileproviderhost_loopback.{h,cpp}`, `MAC/fileproviderhost_factory.cpp`, `src/common/vfs.{h,cpp}`, `src/gui/MacOSXBundleInfo.plist`, `admin/osx/install_dev.sh`, `admin/osx/test_dev_packaging.sh`, `test/fileprovider/**` (static mode and L0 script only), `MAC/test/testxpcadapter.mm` (host tests). Input: the debugger's unbuilt diff `/private/tmp/claude-501/-Users-mbuonaccorsi-Repos-owncloud-client/b9eccbcf-5d3b-4289-a1e2-584e61cc399c/scratchpad/fp/debug/patch/proposed.diff` (treat as unreviewed) and the L0 report.
- Registration: once per process before the first addDomain, `pluginkit -a <main bundle>/Contents/PlugIns/FileProviderExt.appex`; if addDomain still fails with -2001/-2014: `lsregister -f -R <app bundle>`, `pluginkit -a` again, retry addDomain once. Never block the main thread (async QProcess or the host's queue). Log each step. Don't touch `Utility::startShellIntegration`.
- `fileproviderhost.h`: `virtual void domainUserEnabled(std::function<void(const QString &error, bool enabled)>) = 0;` `Q_SIGNAL void domainUserEnabledChanged(bool enabled);` (via NSFileProviderDomainDidChange, main thread, only on change); `virtual void openProviderSettings() = 0;` (`[FIFinderSyncController showExtensionManagementInterface]`; link FinderSync.framework in a file you own or report the CMake line for W3-A). Loopback reports enabled with a test hook to flip it.
- `vfs.h`: `BackendState::DisabledByUser`, `virtual void openProviderSettings() {}`; no behaviour change elsewhere.
- Remove the URL fallback route. Guard the `onMainThread` teardown race (block arriving during/after ~QCoreApplication dropped safely).
- `MacOSXBundleInfo.plist`: CFBundleName + CFBundleDisplayName = application name.
- `install_dev.sh --register` (lsregister + pluginkit -a). Probe prints `DOMAIN_USER_DISABLED`/`DOMAIN_USER_ENABLED`. `live_gate_l0.sh` fails fast with a clear instruction when the domain is disabled.
Exit: BUILD, TEST, OFF; `TEST -R XpcAdapter`; `test_dev_packaging.sh`; `live_gate_l0.sh --dry-run`. After merge the orchestrator re-runs L0 from a fresh ditto copy without manual registration (must pass 9/9). Test-engineer: domainUserEnabled + change signal on loopback; registration command construction via the host seam; teardown-race guard.

### W3-C Extension write path
Owns `EXT/FileProviderExt/**`, `EXT/FileProviderExtTests/**`, `EXT/Shared/OCFileProviderInterfaces.h`. Read plan §4.5, §4.7; backendservice.h rules on fields/options/remainingFields.
- createItem/modifyItem/deleteItem forward the template/item dict, raw fields and options, base version, optional read FileHandle on the contents URL (regular files only); each call a new transfer id with a Progress. Reply mapping: item, remainingFields (always 0), shouldFetchContent. Template serialisation Item → dict with the same keys. Info.plist `NSExtensionFileProviderSupportsFailingUploadOnConflict = true`. Hello ok=false → log, exit(0). `isRestricted = true`. Keep the metadata-only modifyItem local success. Leave materializedItemsDidChange, custom actions, decorations for W4-D. Use the VersionConflict hook (`modifyFailsOnConflict = options.contains(.failOnConflict)` on modifyItem).
Exit: XCT; BUILD; `test_dev_packaging.sh`. Test-engineer: exact fields/options/base version forwarded; handle only for regular files with .contents; cancel → cancelTransfer; template round trip; hello-false exit path (exit injected).

### W3-E Upload primitives
Owns `MAC/transfermanager.{h,cpp}`, `MAC/conflictpolicy.{h,cpp}`, `MAC/test/testtransfermanager.cpp`, `MAC/test/testconflictpolicy.cpp`. Read plan §4.5, §4.7; ruling 12/13 (checksum); existing download lifecycle (abortAll, watchdog, authenticationFailed).
Publish `void upload(Account*, const QUrl &davUrl, const QString &relPath, int fd, qint64 mtime, std::optional<QString> ifMatchEtag, const QString &transferId, std::function<void(const Error &, const QString &etag, const QString &fileId, int httpStatus)>);` — PUTFileJob with a QFile on the fd (callee owns/closes); headers X-OC-Mtime, OC-Checksum (account's preferred type, computed from the fd), If-Match only when given; same cap/watchdog/cancel/abortAll as downloads; 412 → VersionConflict, 404/409 → NoSuchItem, 507 → InsufficientQuota, 401 → NotAuthenticated, 403 → NotPermitted. `conflictpolicy`: `conflictFileName()` (Utility::makeConflictFileName), `isExcludedName()` (.DS_Store, Office lock files, exclude list), pure decision functions for every row of plan §4.7.
Exit: `TEST -R "TransferManager|ConflictPolicy"`, full TEST. Test-engineer (FakeAM setHonourIfMatch(true)): header presence/absence, each status mapping, fd closed on every path, cancel/abort, decision table.

### W3-A Wiring + in-process e2e (after W2-A merges)
Owns `MAC/domaincontroller.*`, `MAC/vfs_mac.*`, `MAC/spacebackend.*`, `MAC/remotechangescanner.*`, `MAC/offlinespaceservice.*`, `MAC/xpcbackendadapter_mac.*`, `MAC/CMakeLists.txt`, `MAC/test/CMakeLists.txt`, `MAC/test/testfpintegration.cpp`, fix-ups to those classes' tests.
- Default factory creates SpaceBackend.
- Attach must not depend on the network: attachSpace completes once the domain is set up and the SpaceRow written; start() runs in the background; on ServerUnreachable/NotAuthenticated the Space reports Offline and start() is retried on setHostState(Online), spaceChanged and a 30 s timer; routed calls meanwhile reply ServerUnreachable (keeps offline launch from a permanent SetupError and FolderManFileProviderTest green). Decide whether OfflineSpaceService is still needed; delete if not.
- Adapter uses OCFPBackendInterface()/OCFPExtensionInterface() from EXT/Shared/OCFileProviderInterfaces.h; `static_assert(DomainController::protocolVersion == OCFP_PROTOCOL_VERSION)`.
- Transfer progress → host->reportTransferProgress. CMake: add the link line W3-H reports (FinderSync.framework).
Exit: `TEST -R "FpIntegration|DomainController|SpaceBackend|FolderManFileProvider"`, full TEST, OFF. Test-engineer (FpIntegration: FolderMan + plugin code + loopback host + FakeAM via BackendService): add FP folder → root list → Space list → paged folder list → fetchContents bytes → remote change → requestScan → enumerateChanges; two Spaces; attach with server unreachable then recovery; remove folder → domain + db removed; app-quit sequence.

### W3-P Probe full mode + L1 gate (after W2-A and W3-H merge)
Owns `test/fileprovider/**`. `owncloud-fpprobe --fake-server`: real DomainController + real SpaceBackend + real host against a FakeAM account; domain id `fpprobe-fake`; two Spaces; seeded tree incl. a 5,000-entry folder and case/normalisation clashes (report before working around test-util linking problems). Control channel (stdin or FIFO) mutating the fake server and triggering requestScan: add, edit, rename, move, delete, scan, offline, online, quit. `live_gate_l1.sh` with the same guards/timeouts as L0. Exit (worktree): BUILD; `live_gate_l1.sh --dry-run`.

### What L1 must answer (run from /Applications after W3-A, W3-C, W3-H, W3-P merge)
1. Full read chain: both Spaces top-level; listing/paging of the 5,000-entry folder with wall time and main-thread stall; cat with checksum validation.
2. Remote add/edit/rename/move/delete appear after `scan`; capture currentSyncAnchor vs working-set enumeration order with a moving anchor (closes ruling 14).
3. fileproviderd behaviour when a folder container's enumerateChanges replies SyncAnchorExpired: one re-enumeration or a loop?
4. Does the dial still connect with isRestricted = true?
5. Clean quit: disconnect reason shown/logged? downloaded files readable? relaunch recovers without action?
6. Fresh ditto install works with no manual registration; Settings entry name after the plist change.
7. Eviction (fileproviderctl or remove download) then re-fetch.
8. Finder tags/xattrs survive? retry loop from unstored fields?
9. Read-only caps: write attempts (touch, rm) refused cleanly, nothing left pending.
10. Clashing names: second withheld without errors.

### W3-C review rulings (write path) — binding
- Packages (contentType conforms to com.apple.package), symlinks (by URL or template type), FIFOs/other non-regular content, and any create/modify carrying `.contents` with a directory URL fail locally with `excludedFromSync`. Server directories are always `.folder`. Package upload added to "Deliberately not doing".
- `OCFPErrorMissingIdentifierKey` (NSString) in the error userInfo names the missing item; extension fallback when absent: create → parent, modify with parentItemIdentifier changed → new parent, else the item. App side sets it (W3-A: `Error::missingId` in fptypes.h, adapter serialises it, DomainController/SpaceBackend set it — parent id for an unknown/tombstoned parent, else item id).
- deleteItem: NoSuchItem → success (extension only; DomainController keeps replying NoSuchItem).
- createItem nil item + nil error = "not matched", accepted only for mayAlreadyExist + non-directory template + no URL at all; otherwise cannotSynchronize. App (W4-A) replies with an Item with empty id for "not matched"; the adapter (W3-A) sends a nil item for an empty id.
- Hello reply carries `appProtocolVersion`. Extension on ok=false: app newer → exit(0); app older → stay up, drop the connection, fail requests fast (serverUnreachable), bell ≤ 1 per 60 s, cleared by an accepted hello; equal → drop, serverUnreachable. App side (W3-A): DomainController requests extension termination ONLY when the extension's version is older than the app's.
- isRestricted = true (L1 confirms the dial). VersionConflict → localVersionConflictingWithServer only for modify with failOnConflict (macOS 26+), else cannotSynchronize.

### Orchestrator decisions (Wave 3)
- conflictpolicy: two directories with the same name adopt the server item (merge) with or without mayAlreadyExist; files keep §4.7; a type mismatch stays a collision.
- Test hygiene: `OWNCLOUD_DISABLE_FAVLINKS` (set by testutilsloader) makes Utility::setupFavLink a no-op so unit tests never touch the user's Finder sidebar.

## Live Gate L1 result and Wave 4 final briefs

Tip at the time of writing: `fb7a0a23c` (Wave 3 fully merged). L1 report: `scratchpad/fp/l1-run1/report.txt`.
`MAC` = `src/plugins/vfs/mac`, `EXT` = `shell_integration/MacOSX/OwnCloudFileProvider`. BUILD / TEST / OFF / XCT shorthand as in the Wave 2 briefs.

### L1 verdicts that touch a design decision

| L1 answer | Verdict |
|---|---|
| Q2: `currentSyncAnchor` is asked before the working-set enumeration | Closes the residual risk of the keyset-paging ruling. No change to `currentSyncAnchor`; the `startSeq` signal on the last page stays as a cheap safety net. |
| Q3: fileproviderd never called `enumerateChanges` on a folder container | The "non-working-set container replies SyncAnchorExpired" rule stays; it is unreachable in practice and harmless. Signalling the working set only is confirmed as sufficient. |
| Q4: dial and hello work with `isRestricted = true` | Stays `true`. The URL route is gone for good. |
| Q1: 5,000 entries, backend 300 ms, worst main-thread stall 279 ms | Backend stays on the GUI thread (plan risk 4 accepted). Re-measure at the final gate with writes and pinning active. |
| Q5: quit, offline reads, relaunch | Lifecycle design confirmed. |
| Q6: self-registration | Confirmed. `install_dev.sh --register` remains a convenience only. |
| Q8, Q9: read-only domain refuses xattr, tag and write attempts cleanly | Nothing to change now. The stored-versus-discarded field rule (`remainingFields` always 0, unstored fields discarded) is kept for Wave 4 and must be re-tested once writable (L2 question 6). |
| Q7: eviction not tested (`fileproviderctl` has no `evict` here) | Open. W4-D adds a probe `evict` command; L2 answers it. |
| Settings entry shows "owncloud-dev" | Cosmetic. L2 records the name after the `CFBundleName` change. |

No transport, schema or protocol change follows from L1.

### Wave 4: five packages, all can start now

Ownership is disjoint. Nothing in this wave depends on another package of this wave at compile time.
Common rules as before: read the binding rulings above; never launch a stock-identity app; report unplanned file names.

#### W4-A Backend writes

Owns: `MAC/spacebackend.{h,cpp}`, `MAC/remotechangescanner.{h,cpp}`, `MAC/itemconversion.{h,cpp}`, `MAC/test/testspacebackend.cpp`, `MAC/test/testremotechangescanner.cpp`, `MAC/test/testitemconversion.cpp`, `MAC/test/testfpintegration.cpp`.
Read: plan §4.5, §4.7; `conflictpolicy.h`, `transfermanager.h` (upload); the W3-C review rulings; ruling 12 (depth-0 PROPFIND after upload).

- `writable()` returns true. Capabilities come from `perms` through the existing `toItem`.
- `createItem`, folder: `MkColJob`, then a depth-0 listing, upsert, reply `toItem`. Same-name directory already on the server: adopt it (orchestrator decision, Wave 3).
- `createItem`, file: `isExcludedName` → `ExcludedFromSync`. Otherwise `TransferManager::upload` without `If-Match`, then depth-0 listing, upsert, reply. Name collision: the conflictpolicy decision (adopt when `mayAlreadyExist` or size and checksum match, else `FilenameCollision` carrying the server item).
- `createItem` with `mayAlreadyExist`, no contents, non-directory, and no server item of that name: complete with no error and an `Item` with an empty id ("not matched").
- `modifyItem`, contents: upload with `If-Match: <stored etag>`. On 412: with `failOnConflict` reply `VersionConflict`; otherwise upload the local content as a sibling named by `conflictFileName`, then reply with the server's current item for the original id and `shouldFetchContent = true`. On 404 or 409: re-create under the parent if it exists, else `NoSuchItem` with `missingId` = the parent.
- `modifyItem`, rename or reparent: `MoveJob` (destination = full URL path, see recon). Cross-Space moves never arrive (DomainController refuses them). Combined rename plus content change: move first, then upload.
- `modifyItem`, `contentModificationDate` only: store `mtime`, no server call. All other unstored fields are accepted and discarded; `remainingFields` is 0.
- `deleteItem`: `DeleteJob`; 404 is success. File whose stored etag differs from `baseVersion`: reply `DeletionRejected` with the current item. Directory without the recursive option and with live stored children: `DirectoryNotEmpty`. Tombstone on success.
- After every successful write: upsert the server's row from a depth-0 listing (ruling 12). If that listing fails, reply from the reply headers with an empty checksum.
- Quota 507 → `InsufficientQuota`; 403 → `NotPermitted`.
- Going not-Online aborts in-flight listings and transfers of the Space (completions get `ServerUnreachable`, or `NotAuthenticated` for SignedOut).
- A request for a Space whose `start()` has not finished keeps replying `ServerUnreachable`; the system retries (accepted).
- Update `testRequestsWaitForTheStart` and any other test pinning `NotPermitted` writes.

Exit: `TEST -R "SpaceBackend|RemoteChangeScanner|FpIntegration|ItemConversion"`, full TEST, OFF.
Test-engineer (FakeAM with `setHonourIfMatch(true)`): every row of plan §4.5 and §4.7; headers (`If-Match` on edits only, `X-OC-Mtime`, `OC-Checksum`); upload then scan yields zero change events; unmatched `mayAlreadyExist`; delete 404; `DeletionRejected`; `DirectoryNotEmpty`; excluded names; 507; rename plus edit in one call; descriptors closed on every path; abort on Offline; invariant "never two live rows with the same (parent, name)" after every scenario.

#### W4-B Status and lifecycle

Owns: `MAC/domaincontroller.{h,cpp}`, `MAC/vfs_mac.{h,cpp}`, `src/gui/folder.{h,cpp}`, `MAC/test/testdomaincontroller.cpp`, `MAC/test/testvfsmac.cpp`, `test/testfoldermanfileprovider.cpp`.
Read: plan §2.1 "App not running", §4.8; `fileproviderhost.h` (`domainUserEnabled`, `domainUserEnabledChanged`, `openProviderSettings`); `vfs.h` (`HostState`, `BackendState::DisabledByUser`).

- `Folder` pushes `Vfs::setHostState`: Paused when the folder is paused; SignedOut when the account state is signed out or needs credentials; Offline when the account is not connected; Online otherwise. Push on every change of account state or pause, and once after `started()`. Nothing calls `setHostState` today.
- `Folder` maps `backendStateChanged` into its engine-less sync state: Idle and Busy → Success; Offline → the closest existing offline or unavailable status with a message; Error → Error with the message; DisabledByUser → Error with "Switched off in System Settings". Pause and unavailability keep precedence (extend `updateEngineLessSyncState`). Report which `SyncResult` statuses you used.
- `VfsMac::openProviderSettings()` forwards to the host.
- `DomainController`: call `domainUserEnabled` after every successful `addDomain`; on disabled emit `spaceStateChanged(…, DisabledByUser, …)` for every Space; on `domainUserEnabledChanged(true)`: `reconnectDomain()`, signal the working set, `requestScan()` on every Space.
- SignedOut: every Space gets the state (requests reply `NotAuthenticated`), then `disconnectDomain("Signed out of <host>", temporary = true)`. Back to Online: `reconnectDomain()`, `signalErrorResolved(NotAuthenticated)` and `(ServerUnreachable)`, forced scan.
- Paused: per Space only; the domain stays connected.
- Retry a pending `start()` also on `SpacesManager::spaceAdded` and `ready`, not only on the 30 s timer.
- Quit and relaunch sequences stay as merged; add no second disconnect.

Exit: `TEST -R "DomainController|VfsMac|FolderManFileProvider"`, full TEST, OFF.
Test-engineer: each row of plan §4.8 against loopback-host call logs; the HostState pushed for each account and pause combination; state mapping with precedence; disabled then enabled; sign-out then sign-in order of host calls; a paused Space does not disconnect the domain; start retried on `spaceAdded`; classic folders never receive `setHostState` side effects.

#### W4-C TUS extraction (libsync)

Owns: `src/libsync/tusuploadjob.{h,cpp}` (new), `src/libsync/propagateuploadtus.{h,cpp}`, `src/libsync/CMakeLists.txt`, `test/testtusuploadjob.cpp` (new), `test/CMakeLists.txt`, `test/testutils/syncenginetestutils.{h,cpp}` (only if the fake lacks TUS verbs).
Read: plan Phase 5; recon-macos TUS note; `propagateuploadtus.cpp`.

- `TusUploadJob(Account*, const QUrl &davUrl, const QString &relPath, std::unique_ptr<QIODevice>, qint64 size, qint64 mtime, const QByteArray &checksumHeader, QObject *parent)`, exported. Creation-with-upload POST, PATCH chunks limited by `tusSupport().max_chunk_size`, HEAD to resume from a given `Location` (`setResumeUrl(QUrl)`, `uploadUrl()`, `offset()`), signals `progress(qint64, qint64)` and `finished`, accessors for etag, file id and HTTP status, `abort()`.
- `PropagateUploadFileTUS` uses it; one implementation only.

Exit: full TEST and OFF with the existing upload tests unchanged; `TEST -R TusUploadJob`.
Test-engineer: create plus chunked upload; resume from a stored URL and offset after a dropped PATCH; server-reported offset mismatch; abort; headers and metadata identical to the old implementation (golden comparison against the pre-refactor requests).

#### W4-D Extension pinning, eviction probe, L2 gate script

Owns: `EXT/FileProviderExt/**`, `EXT/FileProviderExtTests/**`, `test/fileprovider/**`.
Read: plan §2.6, §4.6; L1 answers Q7 to Q9.

- Extension: `NSFileProviderCustomAction` ("Always Keep Downloaded" and its inverse, forwarded with `performActionWithIdentifier:onItemsWithIdentifiers:`), `NSFileProviderItemDecorating` badge for `pinned`, `Info.plist` action and decoration entries (activation rules on the item's pinned state), `contentPolicy` from the dictionary, `materializedItemsDidChange` enumerating `enumeratorForMaterializedItems()` and sending ids in batches of 500 with `isLastBatch`.
- The backend replies `Unsupported` to `performAction` until Wave 5; the extension must surface that as a clean error.
- Probe: control commands `evict <path>` (`evictItem`), `download <path>` (`requestDownload`), `pin <path>` and `unpin <path>` (direct `performAction` on the backend), `materialized` (dump the store's materialised ids).
- `live_gate_l2.sh`: the write and lifecycle matrix below, same guards and timeouts as L1. Keep `test_live_gate_l1_logic.sh` style checks for its parsing logic.

Exit: XCT; BUILD; `test_dev_packaging.sh`; `live_gate_l2.sh --dry-run`.
Test-engineer: action identifiers and forwarding; decoration only when pinned; policy mapping; materialised batching (0, 1, 500, 501 items); `Unsupported` handling.

#### W4-E Mode switching and provider-settings button

Owns: `src/gui/folderman.{h,cpp}`, `src/gui/FoldersGui/**`, `src/gui/folderwizard/**`, `src/gui/newaccountwizard/**` (only if needed), a new `test/testfileprovidermodeswitch.cpp` registered by handing the CMake line to the orchestrator (W4-C owns `test/CMakeLists.txt`).
Read: plan §2.7; the W2-D ruling (per-account key, no mixed accounts); `Folder::userVisiblePath()`.

- Account-level switch only. "Use virtual files for this account" (classic → File Provider): every folder idle and fully synced, else refuse with a message; confirm; remove each classic folder keeping its files on disk; `setAccountUsesFileProvider(true)`; add a File Provider folder per Space; tell the user the old directory is now an unsynced copy.
- "Stop using virtual files" (File Provider → classic): confirm with the warning that downloads are removed and unsynced edits are preserved by the system; remove every File Provider folder (the last one removes the domain); `setAccountUsesFileProvider(false)`; create classic folders under the default sync root through the existing initial-folder path; show the preserved-data location if the plugin logged one.
- Offered only when `preferredVfsModeForNewFolders() == MacFileProvider` (or the account already uses it).
- Folder row: when the folder's `Vfs::backendStateChanged` reports `DisabledByUser`, show a button "Open System Settings" calling `folder->vfs().openProviderSettings()`. Track the state by connecting to the signal; do not depend on W4-B's Folder changes.

Exit: BUILD, TEST, OFF.
Test-engineer (loopback host): both directions end with the right folder modes, key state and no leftover stub or domain; refusal when a classic folder is busy or has errors; classic files untouched after switching; a failure halfway (one Space fails to add) leaves a consistent account and is reported; nothing offered when the plugin is absent; no mixed account reachable.

### Live Gate L2 (after Wave 4 merges; branded build from /Applications)

Run with the fake-server probe, then once by hand against local oCIS for the items marked (oCIS).

1. Create, edit, rename, move and delete from the shell reach the server; each ends with no pending item after 15 s.
2. Conflict: remote edit plus local edit yields a conflict copy on the server, the original converges to the server version, and no data is lost.
3. Safe-save by a real application (TextEdit via `osascript`, and one Office or iWork document if installed) round-trips without temp files left on the server (oCIS).
4. Name collision on create; excluded names (`.DS_Store`) stay local; quota error surfaces.
5. Delete of a remotely changed file is rejected and the server version reappears.
6. xattr and Finder-tag writes on a writable item: do they stick locally, do they loop, how many `modifyItem` calls arrive? This decides whether any unstored field must be persisted.
7. Eviction through the probe `evict` command, then re-fetch (closes L1 Q7); `materialized` reflects both.
8. Pin action appears in the Finder menu definition (plist check) and replies cleanly while the backend is still unsupported.
9. Sign-out and sign-in (probe `offline` / `online` plus a SignedOut command): Finder-visible state, requests fail fast, recovery without action.
10. Pause of one Space leaves the other usable.
11. Provider switched off in System Settings: state reported as DisabledByUser; switching on recovers. (Manual toggle by the user.)
12. Mode switch both ways on a real account (oCIS): classic files kept, domain removed with the preserved-data location reported.
13. Main-thread stall and wall time for the 5,000-entry folder and for 200 small uploads.
14. Settings entry name and the "not running" text in Finder (manual observation).

### Notes carried to Wave 5

- W5-A backend pinning and materialised tracking; W5-B TUS in `TransferManager` using `TusUploadJob`, upload-resume rows in the store (schema v2).
- W5-C CI: a job variant with a dummy team id so `skipPeerRequirement` regressions are caught; macOS-only guards for the live-gate logic test; `AppConfigTest::testConfigPath` made branding-independent or skipped in branded builds.
- Deliberately not doing, added: package upload; per-Space (mixed) virtual-files accounts; progress display for backend Busy state.

## Wave 4 rulings (as built)

Recorded from the orchestrator's tracker at tip `4836f4820`. These describe merged behaviour and are binding for Wave 5.

**Create and edit**
- `createItem` with `mayAlreadyExist` and contents: compare with the server item (checksum, else size plus mtime). Equal: adopt. Different: conflict copy, reply with `shouldFetchContent = true`.
- Every PUT that must not overwrite sends `If-None-Match: *` (already in `TransferManager`).
- 409, or a parent that is live in the store but refused by the server: `CannotSynchronize`.
- A row with an empty etag is listed first, before any conditional request.
- Edit of a tombstoned file with contents is routed to `onEditOfDeleted` (new file, adopt, or copy), and the kept old row is re-announced. Edits whose row is tombstoned while the upload is in flight are saved the same way.

**Move**
- MOVE sends `Overwrite: F` and checks the source and target ids.
- On 404 or 412 the backend runs `findMoved` to locate the item before deciding.

**Delete**
- Delete 404 goes to `onDeleteNotFound`, which lists the folder first.
- Recursive folder delete: the backend walks the subtree unless `children_etag` is current and the whole subtree is listed. Every entry must be known (id, parent, name, type, version). Limits: 200 directories, 5,000 entries. The DELETE carries `If-Match` with the walked etag. Anything else replies `DeletionRejected` and requests a scan.
- A recursive delete of a never-opened (unlisted) folder is rejected until it has been opened. Wave 5 lifts this (W5-A).
- Open item for W5-A: the anchor check ("deliver before delete").

**Lifecycle**
- An interrupted `start()` while the host is not Online is not reported as an error.
- The materialised set is cleared on every accepted hello.
- Account state Connecting maps to host state Offline.
- The sign-out disconnect is cleared when no Space is signed out any more, including on detach.
- `reconnectDomain` and `signalErrorResolved` run once per domain-level change, not per Space.
- Resolutions are deferred while the provider is switched off, and dropped if their cause has returned.

**Mode switch**
- Classic to File Provider: a final full-discovery sync, a quiet period, a watcher flush and a queued-work check precede the switch. A Problem state blocks it only when it comes from ignored or conflict files; those are reported, with conflict copies named. Dialogs never say "delete".
- File Provider to classic: only for Spaces that existed before; refused when the plugin is missing.

**TusUploadJob (libsync)**
- A `DeviceFactory` supplies a fresh device per request.
- On timeout the job sends HEAD to the upload URL.
- A bad offset is a `ProtocolFailure` and resets the journal entry.
- Queued-abort safety in shared libsync code: `addChildJob` handles a destroyed child, `abortNetworkJobs` is queued, a retry guard was added, and aborting a job held for retry deletes it.

**Known residue**
- A stale-version convergence miss was seen about once in 120 runs of the write model before W4-I and has not been reproduced since. Watch for it in the acceptance run.

## Live Gate L2 result and Wave 5 final briefs

L2 automated run: all steps pass except step 6. Report: `scratchpad/fp/l2-run1/report.txt`.

### L2 verdicts

| L2 answer | Verdict |
|---|---|
| Q6: xattr and Finder tags kept locally with 0 `modifyItem` | The "discard unstored fields" rule is final. Nothing to persist. |
| Q7: evict and re-fetch work | Closes L1 Q7. |
| Q13: 5,000-entry `ls` 8.75 s (L1: 3.74 s), stall still 279 ms | Not blocking, but it more than doubled. W5-A measures where the time goes (suspect: writable capabilities make the system ask per item) and reports; no speculative fix. |
| Step 6a: create collision makes fileproviderd rename the server's existing file | Ruled below; fixed by W4-J before the interactive run. |
| Step 6b: four `InsufficientQuota` replies | Ruled below; gate change only. |

### Ruling 6a: the backend never replies FilenameCollision

Observed: on `FilenameCollision` the system renamed the item we reported as colliding, which is the server's file, possibly another user's. So the collision must be resolved on our side, on the new item only.

- **File create, same name, different content, no `mayAlreadyExist`:** upload the local bytes under the conflict name (`conflictFileName`, `If-None-Match: *`, next name on a further clash, at most 5 tries) and reply with that item. Its filename differs from the template, so the system renames the local file. Signal the working set so the server's original appears.
- **Same content:** adopt (unchanged).
- **Folder on folder:** adopt (unchanged).
- **Type mismatch (file on folder, folder on file):** create under the conflict name as well (MKCOL or PUT), reply with that item.
- **Rename or move onto an existing name (`MOVE` answers 412 with `Overwrite: F`):** move to the conflict name in the target directory and reply with that item.
- `FilenameCollision` stays in the protocol and the extension mapping but no backend path emits it. A test asserts that.

Unverified until re-run: that the system accepts a `createItem` reply whose filename differs from the template without a follow-up rename of anything on the server. The L2 re-run of step 6 is the proof.

### Ruling 6b: quota retries

Four calls with the upload succeeding 20 s after the quota was lifted is consistent with the system's own retry backoff, not a loop; but the gate cannot tell. No backend change. The gate records a timestamp per `createItem` and passes when there are at most 6 calls per minute and the intervals do not shrink. If the re-run shows a tight loop, come back to me.

### W4-J Collision fix (immediate, before the user's interactive L2 run)

Owns: `MAC/spacebackend.{h,cpp}`, `MAC/conflictpolicy.{h,cpp}`, `MAC/test/testspacebackend.cpp`, `MAC/test/testconflictpolicy.cpp`, `MAC/test/testfpintegration.cpp`, `test/fileprovider/live_gate_l2.sh` and its logic test.
Do: ruling 6a; the gate's quota timing (6b); step 6 of the gate asserts that no server-side item other than the new one changed name or id.
Exit: `TEST -R "SpaceBackend|ConflictPolicy|FpIntegration"`, full TEST, OFF; then the orchestrator re-runs L2 step 6 from /Applications.
Test-engineer: each bullet of ruling 6a; the server's original keeps its id, name and bytes in every case; five clashing conflict names in a row end in `CannotSynchronize`, not a loop; no code path returns `FilenameCollision`.

### Wave 5

W5-A, W5-B, W5-C and W5-E start in parallel once W4-J is merged (W5-A and W4-J share `spacebackend.*`). W5-D starts after W5-A merges.

#### W5-A Pinning backend, delete follow-ups, action ids

Owns: `MAC/spacebackend.*`, `MAC/domaincontroller.*`, `MAC/vfs_mac.*`, `MAC/remotechangescanner.*`, `MAC/itemconversion.*`, `src/common/vfs.{h,cpp}`, `EXT/**`, and the tests of those classes including `testfpintegration.cpp`. Uses the `ItemStore` API as it is (W5-B owns `itemstore.*`); report a missing query instead of adding it.
Read: plan §2.6, §4.6; the "Delete" block of the Wave 4 rulings.

- `performAction` pin and unpin: `setPin`, signal the working set, `requestDownload` on pin. Action identifiers move to `EXT/Shared/OCFileProviderKeys.h`, used by Swift, `Info.plist` and the backend.
- `VfsMac::setPinState` / `pinState` / `availability`: resolve the relative path to an id by name through the store. AlwaysLocal as pin. OnlineOnly: evict the item, or each materialised descendant; then `pin = Inherited`; return false if any eviction failed and log the count.
- Anchor check ("deliver before delete"): `DomainController` tracks the highest seq it has delivered through `enumerateChanges`. A delete or recursive delete of a subtree containing rows with a higher seq replies `DeletionRejected` and signals the working set.
- Never-opened folder delete: list inside the delete (the same walk and limits) instead of rejecting.
- Safety net for plan risk 6: one forced full pass (etags ignored, listed directories only) every 6 hours per Space.
- New signal `Vfs::preservedUserDataLocation(const QString &path)`, emitted by `VfsMac` when domain removal preserved data.
- Measure the 5,000-entry listing (L2 Q13): log per-phase times and report the cause of the slowdown.

Exit: `TEST -R "SpaceBackend|DomainController|VfsMac|RemoteChangeScanner|FpIntegration"`, XCT, full TEST, OFF.
Test-engineer: pin and unpin (policy, `meta_rev`, signal, download request); pin survives a remote change; OnlineOnly with one failing eviction; availability for hydrated, mixed and dehydrated subtrees; anchor check accepts after delivery and rejects before; never-opened folder delete within and beyond the limits; forced pass finds a change whose etag did not propagate; action ids identical in plist, Swift and backend.

#### W5-B Resumable uploads in TransferManager

Owns: `MAC/transfermanager.*`, `MAC/itemstore.*`, `MAC/test/testtransfermanager.cpp`, `MAC/test/testitemstore.cpp`.
Read: plan Phase 5; the TusUploadJob block of the Wave 4 rulings.

- Use `TusUploadJob` when the server's capabilities offer TUS and the file is larger than one chunk; otherwise the existing PUT. `If-None-Match` and `If-Match` semantics must be identical on both paths; if TUS cannot express one, that upload stays on PUT. Say which.
- Schema v2: table `uploads` (fingerprint = Space, parent id, name, size, mtime, checksum; upload URL; offset; created). Migration v1 → v2 in place.
- The system re-issues `createItem` / `modifyItem` after an app restart: look the fingerprint up and resume. Drop the row on success, on `ProtocolFailure`, on 404 for the upload URL, and after 7 days.
- Guard against no-progress and timeout loops: at most 3 resumes without offset progress, then start over once, then fail.
- Download resume is not implemented: the extension hands a fresh temp file per `fetchContents`. Record it under "deliberately not doing".

Exit: `TEST -R "TransferManager|ItemStore"`, full TEST, OFF.
Test-engineer: v1 → v2 migration, and v2 opened by this build after a simulated newer version (recreate rule); resume after a dropped PATCH and after reopening the store; stale row dropped on 404 and on `ProtocolFailure`; no-progress guard; small file uses PUT; conditional headers on both paths; cancel removes nothing it should keep.

#### W5-C CI and build hygiene

Owns: `.github/workflows/**`, `MAC/CMakeLists.txt`, `MAC/test/CMakeLists.txt`, `test/CMakeLists.txt`, `test/fileprovider/**`, `test/testappconfig*`.

- macOS jobs build with `BUILD_FILE_PROVIDER=ON`, run the plugin tests and `xcodebuild test`.
- A second configure variant with a dummy team prefix (ad hoc signature, peer team empty by the existing rule) plus a compile-only variant with `OC_CODESIGN_IDENTITY` not `-`, so the `skipPeerRequirement` branch is compiled and unit-tested in CI.
- Explicit source and test lists replace the `EXISTS`-filtered ones.
- Live-gate logic tests registered on macOS only; one shared shell library for L0, L1 and L2.
- `AppConfigTest::testConfigPath` made independent of the branded short name.

Exit: BUILD, TEST, OFF; the workflow passes `actionlint` if available; a branded `build-dev` runs the full suite green.

#### W5-D GUI polish (after W5-A merges)

Owns: `src/gui/folder.{h,cpp}`, `src/gui/FoldersGui/**`, `src/gui/folderman.{h,cpp}`, `src/gui/CMakeLists.txt`, their tests.

- `Folder::backendState()` replaces `isBackendDisabledByUser`.
- Show the preserved-data location (from `Vfs::preservedUserDataLocation`) in a message after folder or account removal and after a mode switch.
- "Always keep downloaded" and "Free up space" on the folder row call `Vfs::setPinState` for the Space root; availability shown from `Vfs::availability`.
- Make the FoldersGui controller testable (export it or compile it into a test) and add the tests that were not possible in W4-E.

Exit: BUILD, TEST, OFF.
Test-engineer: state mapping; the preserved-location message appears once; pin actions hidden for classic folders; controller tests for the mode-switch offer and the settings button.

#### W5-E Documentation and changelog

Owns: `docs/**`, `changelog/unreleased/*`, and the "deliberately not doing" list in `plans/macos-file-provider-vfs.md`.

- Developer guide: identity (`setup_dev_branding.sh`), configure flags, `mac_sign_dev`, `install_dev.sh`, enabling the provider in System Settings, the live gates, how to reset (remove the domain, the config `fileprovider/` directory), known limits.
- User-facing notes: works only while the app runs; packages and symlinks are not uploaded; no mixed accounts; conflict copies; where preserved data goes.
- One changelog entry per user-visible feature.
- Not-doing additions: package upload, download resume, mixed accounts, Busy progress display, orphan-domain cleanup.

Exit: docs build if the repository has a docs build; links resolve.

### Final user acceptance run (after Wave 5, branded build in /Applications, local oCIS)

Automated first: L0, L1, L2 (with the W4-J step 6) all green, plus a new L3 section in the gate for pin, unpin, free-up-space, a TUS upload interrupted by a probe restart, and a recursive delete of a never-opened folder.

Then with the user, by hand:
1. New account with virtual files: all Spaces appear under one Finder location; browse, open, edit, rename, move, delete; changes made in the oCIS web UI appear within about a minute.
2. Safe-save from TextEdit and one Office or iWork application: no temp files on the server, no conflict copies.
3. Conflict: edit the same file in the web UI and locally; a conflict copy appears; nothing is lost; nobody else's file is renamed.
4. Create a file whose name already exists on the server with other content: the local file gets the conflict name; the server's file is untouched.
5. Finder: download badges, "Always Keep Downloaded" and its badge, "Remove Download", quota message text.
6. A large upload (several GB) survives a network drop and an app quit and relaunch without starting over.
7. Quit the app: Finder shows the "not running" reason, downloaded files open; relaunch recovers with no action.
8. Sign out and in; pause one Space.
9. Switch the provider off and on in System Settings: the app shows the state and the button opens the pane.
10. Mode switch both ways on a real account: local files kept, preserved-data location shown.
11. Finder Trash on a never-opened folder; a rejected folder delete brings the children back.
12. Server facts to record: does oCIS honour `If-None-Match: *` on PUT and `If-Match` on a collection DELETE; is `oc:checksums` always present; does a file's etag change on rename or move.
13. Two accounts at once; the official client installed alongside keeps working.
14. Record the Settings entry name, and any occurrence of the stale-version convergence miss.

## Final review and acceptance

Reviewed at tip `f3bed3602` (Merge W5-D).

### Scope of the final architect review

This was a targeted read, not a line-by-line audit of the roughly 17,400 lines of plugin and extension code.

- Read in full or in the relevant part: `domaincontroller.h` (the design documentation), `DomainController::removeSpace` / `drainSpace` / `finishDrain` / `localOnlyContent`, `SpaceBackend::deleteItem` and the delete walk, `Extension.swift` request forwarding, `FolderMan::switchAccountToFileProvider` / `switchAccountToClassic`, the stub-removal sites, the shared libsync diffs (`abstractnetworkjob.*`, `propagateuploadcommon.cpp`, `uploaddevice.h`), `syncscheduler.*`, the upload rules in `transfermanager.h`.
- Checked by search only: every destructive file operation in `src/gui` and the plugin, every synchronous filesystem access to the domain path, conditional request headers, the CI workflow switches, the documentation of known limits.
- Not read: `itemstore.cpp`, `transfermanager.cpp`, `remotechangescanner.cpp`, most of `spacebackend.cpp`, `fileproviderhost_mac.mm`, the Swift files other than `Extension.swift`, `tusuploadjob.cpp`, the tests, the gate scripts. These rest on the per-package reviews and the live gates.
- Nothing was built or run for this review.

### Findings

| # | Status | Severity | Where | Finding |
|---|---|---|---|---|
| F1 | PLAUSIBLE | High (GUI hang) | `src/gui/FoldersGui/accountfolderscontroller.cpp:601`, `:674` | `QFileInfo::exists(userVisiblePath)` runs on the GUI thread on a path inside the File Provider domain. Resolving a name in a directory the system has not enumerated makes fileproviderd call the extension, which calls the app over XPC, and the adapter needs the same GUI thread. The stat would then block until the system's timeout. The gates never exercised this: they use the probe, which has no GUI. The first run of the real app with an account is the acceptance run. |
| F2 | PLAUSIBLE | High (GUI hang on Space removal) | `src/plugins/vfs/mac/domaincontroller.cpp:321-373` (`localOnlyContent`), called from `drainSpace` at `:973` | Same mechanism, larger exposure. `QFileInfo(root).isDir()` at `:324` and `QDir(root).entryList` at `:335` run on the GUI thread on the Space's folder. Subfolders are checked for `SF_DATALESS` before they are entered, but the Space root itself is not, so a never-opened Space is read directly. The walk is also up to 20,000 `lstat` and package lookups on the GUI thread. |
| F3 | CONFIRMED | Medium (scope gap) | `src/plugins/vfs/mac/spacebackend.h` `withheldNames()`; no consumer outside the plugin | Plan §4.7 last row and Phase 4 track L: names withheld for case or normalisation clashes, and items that are never uploaded (packages, symbolic links, excluded names), were to appear in the client's "not synced" list. They are only logged. The user guide documents the limits, but the app shows nothing. |
| F4 | PLAUSIBLE | Medium (other platforms) | `src/libsync/abstractnetworkjob.cpp:363-401`, `src/libsync/propagateuploadcommon.cpp:312`, `:423-429`, `src/libsync/propagateuploadtus.*`, `src/libsync/tusuploadjob.*` | Shared sync-engine code changed behaviour: abort of a queued or retry-held job, the retry guard, child-job bookkeeping, and the TUS upload path of the classic client now runs through `TusUploadJob`. This has only been built and tested on this Mac. Linux and Windows builds, and the classic client's upload behaviour there, are unverified. |
| F5 | PLAUSIBLE | Medium (user experience, by design) | `src/plugins/vfs/mac/domaincontroller.cpp:965-979` | Removing one Space falls back to removing the whole domain when that Space holds a package, a symbolic link, an excluded name, more than 20,000 local entries, or the server is unreachable. Unsynced data is preserved, but every other Space of the account loses its downloads and is enumerated again. Whether pins of the Spaces that stay survive was not checked. This is the safe choice; the cost should be seen once in the acceptance run (step 14). |
| F6 | CONFIRMED | Low (documented limit) | `src/plugins/vfs/mac/transfermanager.h:170`, `spacebackend.cpp:1892`; `docs/macos-file-provider/developer-guide.md:498` | oCIS ignores `If-None-Match: *`. A create is therefore "look, then PUT": a file another user creates under the same name between the two requests is overwritten (the server keeps it as a previous version). The classic client has the same exposure. |
| F7 | CONFIRMED | Low | `src/plugins/vfs/mac/fileproviderhost_factory.cpp:13` | A production build honours `OWNCLOUD_FILEPROVIDER_TEST_ROOT` and silently uses a plain directory instead of the File Provider. A warning is logged (`domaincontroller.cpp:68`). |

Nothing found that deletes or overwrites user data against the rulings. The destructive paths that were read are guarded as ruled: stub removal only through `isFileProviderStubPath`; the classic-to-File-Provider switch keeps local files; new classic folders avoid existing directories; deletes are conditional and walked; Space removal never tombstones before the barrier.

### What must be fixed before the acceptance run

**W6-A (before acceptance): F1 and F2.** One package, in two steps.

1. Verify first. In the fake-server probe add a control command that calls `QFileInfo::exists` on a Space folder from the main thread, immediately after the domain is added and before anything was listed, and time it. If it returns at once on this macOS, F1 is downgraded to a clean-up; if it stalls, it is confirmed.
2. Fix regardless, because the cost is small:
   - `accountfolderscontroller.cpp`: enable "Show in Finder" when the path is non-empty; no filesystem call on the domain path from the GUI thread.
   - `DomainController::localOnlyContent`: `lstat` the Space root first and return "nothing local" when it is dataless; run the walk on a worker thread (plain POSIX and CoreFoundation calls, no store access) and continue the drain decision on the main thread; a walk still running at the drain timeout counts as "cannot check", which falls back to removing the domain.
   - Owns: `src/gui/FoldersGui/accountfolderscontroller.cpp`, `src/plugins/vfs/mac/domaincontroller.{h,cpp}`, `test/fileprovider/**`, the tests of both.
   - Test-engineer: no synchronous filesystem access to the domain path remains on the main thread (a grep-level test plus a seam that fails when the walk is entered on the main thread); a dataless root is "nothing local"; the walk's result still triggers the fallback for a package, a symbolic link, an excluded name and the entry limit; timeout path.
   - Exit: full suite with the option ON and OFF; L2 "remove one Space while another stays" step re-run on a Space that was never opened.

**Later (not blocking the private build):**
- F3: surface withheld and never-uploaded items in the "not synced" list.
- F4: build and run the suite on Linux and Windows before anything is proposed upstream.
- F5: keep the Spaces that stay when one Space falls back (needs a system API for per-subtree preservation that does not exist today; revisit).
- F6: nothing to do short of a server change.
- F7: compile the loopback host out of non-test builds.

### Wave 5 rulings (as built)

Recorded from the merged headers (`domaincontroller.h`, `spacebackend.h`, `transfermanager.h`) and the orchestrator's tracker.

**Removing a Space (rule A)**
- A Space's items are never announced deleted while the system may still hold a local change below them.
- Every Space goes (the last one, account removal, leaving File Provider mode): the domain is removed with `PreserveDirtyUserData`.
- One Space goes and others stay: the local folder is checked from metadata only. A package, a symbolic link, an excluded name other than `.DS_Store`, more than 20,000 entries, or an `ExcludedFromSync` reply since the app started sends that Space down the "whole domain" path. Otherwise the Space drains: its service runs again, the host sets a barrier on its root (`waitForChangesBelow`), and its rows are tombstoned when the barrier passes.
- The drain falls back to removing the domain when the barrier fails, takes longer than 2 minutes, the service cannot start, or the server is unreachable. The domain is then set up again for the Spaces that stay.
- Every removal is persisted until done (`FileProvider/<account uuid>/removingSpaces`) and resumed at the next start, also for an account with no File Provider folder left (`resumeOrphanedRemovals`).
- A `createItem` with `DeletionConflicted` under a Space that is gone replies `CannotSynchronize`, so the item stays local.

**Preserved data**
- The location the system reports is recorded in `OCC::FileProviderPreservedData` (settings) and announced through its notifier; `FolderMan` relays it and the folder list shows a notice the user can dismiss.

**Deletes**
- Deliver before delete: a delete of an item, or of a folder holding an item, whose latest change the system has not been given replies `DeletionRejected` and signals the working set.
- A never-opened folder is listed inside the delete and deleted with what the server has in it, within the walk limits (200 folders, 5,000 entries).

**Pins**
- AlwaysLocal pins the item and requests the download; everything below inherits.
- OnlineOnly is refused when a folder above is AlwaysLocal. Otherwise pins become Inherited and the item, or each materialised file below it, is evicted, after the system has been given the pin change.
- Failed evictions are counted and reported (`evictionsFailed`).

**Scanner**
- Every 6 hours one pass per Space is a full one (etags ignored, every listed directory listed). It stays due until one ends without error.

**Uploads**
- TUS only for resumable uploads: a resume store is set, the server offers creation-with-upload, the file is larger than one chunk, a checksum and a positive mtime are sent, and no `If-Match` is asked. `If-Match` uploads stay on PUT.
- A resumed upload that the HEAD reports as already complete is not a success: it ends with `CannotSynchronize`, the row is dropped, and the caller looks at what the server has.
- No-progress guard and row expiry as in `transfermanager.h`.

### Acceptance checklist

**Before the user sits down (automated, by the orchestrator):** W6-A merged; full suite green with the option ON and OFF; branded build signed with team `CXRPKP22Y7` and installed in `/Applications`; L0, L1 and L2 green from that install.

**With the user, about an hour.** Needs: local oCIS with a personal Space and one project Space, a second oCIS user or the web UI in a browser, the official ownCloud client installed. Keep `log stream --predicate 'process == "owncloud-dev" OR process == "FileProviderExt"'` running in a terminal.

| # | Do | Look for |
|---|---|---|
| 1 | Start `owncloud-dev` from `/Applications`. Add the oCIS account and choose virtual files. | The wizard asks for no local folder. The app stays responsive. The folder list shows one row per Space, green. |
| 2 | If the rows say "Switched off in System Settings": press the button. Switch the provider on. | The pane opens. The rows turn green without a restart. Note the name the provider is listed under. |
| 3 | In System Settings switch the provider off, wait 10 s, switch it on. | Rows show the switched-off state, then recover. Finder location stays. |
| 4 | Open the Finder sidebar location. Open both Spaces and a subfolder. | Both Spaces are top-level folders. Folders list quickly. Files show the cloud badge; nothing downloads on its own. |
| 5 | Open a file. Edit and save it in TextEdit. Then the same with one Office or iWork document. | The file downloads and opens. After saving, the web UI shows the new content, no temp files and no conflict copy. |
| 6 | In Finder: create a folder and a file, rename one, move one into the folder, delete one. | Each change appears in the web UI within a few seconds. |
| 7 | In the web UI: upload a file, rename one, delete one. | Finder follows within about a minute. |
| 8 | Conflict: change a file in the web UI, then at once edit and save the same file locally (before Finder shows the change). | A conflict copy appears next to it with both versions intact. No other file is renamed. |
| 9 | Create collision: in the web UI create `clash.txt`. Before Finder shows it, create a different `clash.txt` locally. | The local file ends up under a conflict name. The server's `clash.txt` keeps its content and name. |
| 10 | Right-click a folder: "Always Keep Downloaded", then its inverse. Right-click a downloaded file: "Remove Download". | The menu entries exist. The pinned folder downloads and shows its badge. The removed download shows the cloud badge again. |
| 11 | Put a never-opened folder (created in the web UI, with files in it) in the Trash from Finder. | The folder goes on the server too. No error badge stays. |
| 12 | Copy a file of several GB into a Space. Mid-upload switch Wi-Fi off for 30 s, then on. Mid-upload quit the app and start it again. | The upload continues rather than starting over (watch the log for a resume), and completes. |
| 13 | Quit the app. Open a downloaded file, then a not-downloaded one. Start the app. | Finder shows that the app is not running. The downloaded file opens; the other fails cleanly. After the start everything works with no action. |
| 14 | Sign out of the account, then sign in. Pause one Space, then resume it. | Signed out: Finder shows the reason; nothing hangs. Paused: the other Space keeps working. |
| 15 | Put a `.pages` (or any package) in the project Space and make an edit elsewhere in it while offline or paused, so that it is pending. Then remove that Space's sync in the app while the personal Space stays. | The app does not hang. A notice names where the unsynced items were kept; the package and the edit are there. The personal Space comes back and works. Note whether its downloads and pins survived. |
| 16 | Add a second account (a second oCIS user) with virtual files. | A second Finder location. Each lists only its own Spaces. |
| 17 | Mode switch: on one account choose to stop using virtual files; later switch it back. | Dialogs never say files are deleted. To classic: a normal sync folder downloads; a preserved-data notice appears if anything was unsynced. Back: the old local folder stays as an unsynced copy and is named in the message. |
| 18 | Start the official ownCloud client beside it. | Both run. The official client's folders, Finder badges and settings are untouched. |

**Server facts to record during the run** (from the log or with `curl` against oCIS):
- `PUT` with `If-None-Match: *` on an existing file: honoured (412) or ignored (overwrites).
- `PUT` with a stale `If-Match`: 412 or 409.
- `DELETE` of a collection with a stale `If-Match`: refused or carried out.
- `MOVE` with `Overwrite: F` onto an existing name: 412 or overwritten.
- Is `oc:checksums` present on every file in a PROPFIND, including freshly uploaded ones.
- Does a file's etag change on rename or move.

**Also note:** the Finder texts for "not running", signed out and quota; any hang of the app window (F1, F2); any file that ends up with a stale version after an edit (the convergence miss seen once before W4-I).

**Pass:** steps 1 to 18 without data loss, without a hang longer than a second or two, and without a stuck pending item. Anything else comes back as a finding with the log excerpt.
