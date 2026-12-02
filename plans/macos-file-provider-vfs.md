# Blueprint: native macOS virtual files (Apple File Provider) for the ownCloud desktop client

Status: plan only; no code has been changed. Repo paths are relative to the repository root (master at `a0eb60333`, 2026-12-01).

**Current target: a private local build.** The first goal is a build that runs on the developer's own Mac. It has its own app ID so it can sit beside an installed official ownCloud client, it is signed with the developer's own paid Apple Developer team, and it is tested against a local oCIS server. Section 11 describes that setup. Upstream release questions (which ownCloud team ID signs releases, notarisation, the Craft pipeline) are deferred until the work is proposed upstream, if it ever is.

How to read the evidence in this document:

- **[repo]** means I read the cited lines myself in this session.
- **[recon]** means the claim comes from one of the four exploration reports and I did not re-read it.
- **[apple]** means I read it on the linked Apple documentation page in this session.
- **[nc]** means I read it in the Nextcloud desktop repository (`nextcloud/desktop`, master) in this session.
- **[unverified]** means it is from memory or inference. Every such item is either checked by the Phase 0 spike or listed in section 8.

---

## 1. Executive summary and recommended architecture

### Approach

Build a **thin, sandboxed File Provider extension** (Swift, `NSFileProviderReplicatedExtension`) that holds no credentials, no database and no network code. It forwards every system callback over **NSXPC** to the running Qt app. All server I/O, OAuth, the item database, sync anchors and remote change detection live in the main app, in a new **`mac` VFS plugin** (`Vfs::Mode::MacFileProvider`) built from the existing WebDAV jobs and the existing `Account`. A File Provider space is still a `Folder` for the GUI, settings and lifecycle, but **its `SyncEngine` never runs**: the operating system owns the local tree, and the plugin is the server side of it. There is **one File Provider domain per account**, with each synced oCIS Space as a top-level folder in it.

The reasons, in order of weight:

1. **Refresh-token rotation allows exactly one refresher.** A second process that refreshes from the same refresh token logs the user out and deletes the keychain entry: `oauth.cpp:542-543` clears the token on `invalid_grant`, `credentials.cpp:251-256` then calls `finishFailedRefresh()`, which calls `forgetSensitiveData()` (`credentials.cpp:371-376`) [repo]. Nextcloud's extension can talk to the server itself only because Nextcloud uses long-lived app passwords, pushed to the extension over XPC (`configureAccountWithUser:userId:serverUrl:password:userAgent:`) [nc]. ownCloud has no equivalent.
2. **The main app already has everything except the File Provider glue**: the authenticated `Account` with 401 retry and job queueing, exported `PropfindJob` / `GETFileJob` / `MkColJob`, checksum validation, Spaces discovery with a 30 s etag poll, and an in-memory fake server for tests (`FakeAM`). Windows hydration already runs as a direct `GETFileJob` on the GUI thread outside the sync engine (`src/plugins/vfs/win/vfs_win.cpp:223-280`) [repo]. This design is the same pattern with a process boundary in front of it.
3. **The sync engine's local half cannot be pointed at a File Provider domain.** It scans with `readdir`/`lstat`, writes temp files and placeholders into the root, and keeps an exclusively locked SQLite journal inside the root (`syncjournaldb.cpp:110-132`, `:258-262`) [repo]. Inside a domain, every one of those writes is a user edit that comes back as `createItem`/`modifyItem`, and a scan forces enumeration and downloads.
4. **It keeps the new-language surface small.** The extension is about a dozen Swift files of marshalling. The logic that needs tests is C++ and is tested with the existing infrastructure.

The cost: **File Provider works only while the ownCloud app is running.** With the app closed, already-downloaded files stay readable and already-listed folders stay browsable (the system owns that copy); new listings and downloads fail with "server unreachable", and local edits wait in the system's queue. Section 2.1 says how this is presented to the user.

### Component diagram

```
 Finder / apps
      |  (POSIX I/O on ~/Library/CloudStorage/ownCloud-<account>/<Space>/...)
      v
 fileproviderd (macOS)  ---- owns the on-disk replica, its own item DB, eviction
      |  NSFileProviderReplicatedExtension callbacks
      v
+---------------------------------------------------------------+
| OwnCloudFileProviderExt.appex   (Swift, sandboxed, one per    |
|                                  domain = one per account)    |
|   Extension            item/fetch/create/modify/delete        |
|   Enumerator           enumerateItems / enumerateChanges      |
|   BackendConnection    holds the XPC connection, rings the    |
|                        "bell" (Darwin notification) if absent |
|   ServiceSource        NSFileProviderServiceSource (listener) |
+---------------------------------------------------------------+
      ^   one bidirectional NSXPCConnection per domain
      |   (dialled by the app through the File Provider service;
      |    file data crosses as NSFileHandle, never as bytes or paths)
      v
+---------------------------------------------------------------+
| owncloud.app  (Qt, unsandboxed, owns OAuth and the keychain)  |
|                                                               |
|  libowncloudGui: FolderMan / Folder (engine idle) / wizards   |
|        |  Vfs interface (start/stop/unregister/pin/...)       |
|        v                                                      |
|  ownCloud_vfs_mac plugin  (src/plugins/vfs/mac)               |
|    VfsMac                 one per Folder (= per Space)        |
|    DomainController       one per account: domain lifecycle,  |
|                           routes item id -> SpaceBackend      |
|    SpaceBackend           one per Space: the operations       |
|    ItemStore              SQLite, id-keyed, change sequence   |
|    RemoteChangeScanner    etag-pruned PROPFIND walk           |
|    TransferManager        GET/PUT/TUS jobs, progress, cancel  |
|    FileProviderHost (C++ interface)  <-- test seam            |
|      MacFileProviderHost (.mm): NSFileProviderManager + XPC   |
|                                                               |
|  libsync: Account, AccessManager, jobs, SpacesManager         |
+---------------------------------------------------------------+
      |  HTTPS (Bearer token, existing code path)
      v
 oCIS / ownCloud server  (WebDAV per Space, Graph /me/drives)
```

### Phases at a glance (detail in section 7)

| # | Phase | Size |
|---|---|---|
| 0 | Signing, empty extension, domain add/remove, XPC round trip, CI | M |
| 1 | Core plumbing: mode, plugin skeleton, `Folder` tolerance, item store, host seam | M |
| 2 | Read-only MVP: browse, download, remote changes, opt-in UI | XL |
| 3 | Write path: create, edit, rename, move, delete, conflicts | L |
| 4 | Pinning, eviction, Finder actions, status, pause, logout, quit | L |
| 5 | Resumable (TUS) uploads and large-file robustness | M |
| 6 | Mode switching, release signing and notarisation, branding, docs | M, plus work in `owncloud/craft` |

---

## 2. Key decisions

### 2.1 Where server I/O and token refresh live

| Option | Verdict |
|---|---|
| **A. Main-app proxy.** The extension forwards every call; the app does all I/O. | **Chosen.** |
| B. Extension-native (Nextcloud's model). | Rejected: two refreshers trigger the rotation logout above; qtkeychain has no access group, so the extension cannot read the refresh token [recon]; account config and approved certificates are outside the sandbox [recon]; libsync links `Qt::Widgets` and `Qt::QuickControls2` (`src/libsync/CMakeLists.txt:86-93`) [repo], so reuse means Qt inside an app extension, and no reuse means a second WebDAV, TUS, checksum and Spaces client in Swift. |
| C. Hybrid: the app refreshes and hands short-lived access tokens to the extension, which transfers with `NSURLSession`. | Rejected for now: it still needs the app running whenever a token expires, and it duplicates TUS, checksum, proxy and custom-CA handling in Swift. Its one benefit is transfers that survive a busy GUI thread. The protocol in 2.2 leaves the door open: a transfer is a single call (`fetchContents` / `createItem` / `modifyItem` with a file handle), so one call can later be swapped for "give me a token and URL" without touching the database or enumeration design. |
| D. A separate headless Qt helper process that owns the File Provider backend. | Rejected: `Credentials` lives in the GUI library (`src/gui/creds/credentials.h:34`) [repo], interactive login needs the GUI, and a helper that refreshes is a second refresher again. |

**App not running.** The app is normally started at login. For the remaining cases:

- On a clean quit, the plugin calls `NSFileProviderManager.disconnect(reason:options:completionHandler:)` so Finder shows a reason ("ownCloud is not running") instead of generic errors, and calls `reconnect` on start [apple: both methods exist on `NSFileProviderManager`; the "temporary" option is [unverified]].
- After a crash there is no disconnect. The extension waits up to 10 s for the app (2.2), then fails the request with `NSFileProviderError.serverUnreachable`. When the app is back it calls `signalErrorResolved(_:completionHandler:)` so the system retries queued work [apple: method exists; retry behaviour [unverified]].
- When the account is signed out, operations fail with `.notAuthenticated` [apple], which is the documented signal for "the user must sign in".

### 2.2 IPC between the sandboxed extension and the unsandboxed app

**Chosen: one bidirectional `NSXPCConnection` per domain, obtained through the File Provider service API, plus a Darwin notification "bell".**

- The extension implements `NSFileProviderServicing` and vends one `NSFileProviderServiceSource` whose `makeListenerEndpoint()` returns the endpoint of an anonymous `NSXPCListener` [apple: https://developer.apple.com/documentation/fileprovider/nsfileproviderservicesource].
- The app dials in: `NSFileProviderManager.getUserVisibleURL(for: .rootContainer)`, then `FileManager.getFileProviderServicesForItem(at:)`, then `NSFileProviderService.getFileProviderConnection`. Nextcloud's app connects the same way (`src/gui/macOS/fileproviderxpc_mac_utils.mm`) [nc: file exists; call sequence [unverified]].
- The connection is used in **both directions**. The app sets `exportedInterface`/`exportedObject` (the backend protocol, section 3.3) and the extension calls it through `connection.remoteObjectProxy`. Nextcloud does this too: `ClientCommunicationProtocol` is app-to-extension and `AppProtocol` is extension-to-app, both declared in Objective-C headers shared by Swift and the Qt `.mm` code [nc].
- **The bell.** Only the app can dial. If the system launches the extension while no connection exists (app just started, or the extension was relaunched), the extension posts a Darwin notification named `<app group id>.fileprovider.wants-backend` and holds the request for up to 10 s. The app observes the notification and dials. The app also dials every domain eagerly at start and re-dials when the connection is invalidated. [unverified: that a sandboxed extension may post a Darwin notification with an app-group-prefixed name; Phase 0 checks it. Fallback: the app keeps the connection open and re-dials on a 30 s timer.]
- **File data never crosses as bytes or paths.** The extension opens the file and sends an `NSFileHandle` (it is `NSSecureCoding`). The app wraps a `dup()` of the descriptor in a `QFile` and gives it to `GETFileJob`, which writes to any `QIODevice` (`src/libsync/propagatedownload.h:39-41`), or to `PUTFileJob`, which reads from one (`src/libsync/putfilejob.h:38-39`) [repo]. So the app needs no access to File Provider's private storage, and the extension needs no shared container for transfers.
- **Peer check.** Each side calls `NSXPCConnection.setCodeSigningRequirement(_:)` (macOS 13+ [unverified availability]) with "same team, expected bundle identifier". The service is reachable by any process that can open the URL, so the extension must not skip this. Debug builds without a team relax it behind a compile-time flag. `NSFileProviderServiceSource.isRestricted` exists [apple] but its semantics are undocumented on the page; set it to `true` and do not rely on it.
- **Version handshake.** The first call is `hello(protocolVersion:)`. After an app update an old extension process can still be running; on mismatch the app asks it to exit and re-dials. `NSFileProviderError` has `olderExtensionVersionRunning` / `newerExtensionVersionFound` for the system's own view of this [apple].
- **Threading.** XPC calls arrive on arbitrary queues. The adapter posts each to the Qt main thread with a queued `QMetaObject::invokeMethod` and calls the reply block from there. The Windows plugin marshals OS callbacks the same way (`src/plugins/vfs/win/callbacks.cpp:35-65`) [recon].

| Rejected | Why |
|---|---|
| Existing `NSConnection` / Distributed Objects (`src/gui/socketapi/socketapisocket_mac.mm`) | Deprecated, blocking, line-based, cannot pass file descriptors. |
| Unix socket in the App Group container (`QLocalServer`, as on `origin/work/macos-use-local-socket`) | Viable, and the extension could connect on its own. But `sun_path` is 104 bytes and the path is `~/Library/Group Containers/<TEAM>.<rev-domain>/...`, which overflows for long user names or branded domains; passing descriptors needs raw `SCM_RIGHTS` outside Qt; peer authentication and request framing must be hand-built. Keep it as the fallback if the service route proves unreliable in Phase 0. |
| Named Mach service in the App Group namespace, vended by the app | `NSXPCListener(machServiceName:)` needs the name registered with launchd. Nextcloud added a separate login-item app (`FinderSyncBroker`) just for that [nc]. More moving parts for no gain here. |

### 2.3 Item metadata database and sync anchors; reuse of `SyncJournalDb` and discovery

**Chosen: a new `ItemStore`, owned by the main app, one SQLite file per account, built on the existing `SqlDatabase`/`SqlQuery` wrappers (`src/common/ownsql.h`). `SyncJournalDb` and the discovery phase are not reused.**

- Location: `<AppDataLocation>/fileprovider/<accountUuid>/items.db`. Not in the sync root, not in the App Group container. The extension never opens it.
- Why not `SyncJournalDb`: it is keyed by path hash, so a directory rename rewrites the subtree; it has no parent id, no change sequence and no tombstones; it locks exclusively (`syncjournaldb.cpp:258-262`) [repo]; and File-Provider-only columns would have to migrate on every platform. File Provider is keyed by a stable id with `(parent, name)`, which is what `oc:id` gives.
- Why not the discovery phase: `ProcessDirectoryJob` is a three-way merge of local, remote and db. Here there is no local side. What is needed is a remote-only walk, about one class.

Schema (version 1):

| Table | Columns |
|---|---|
| `items` | `id` TEXT PK (`oc:id`), `space_id`, `parent_id`, `name`, `is_dir`, `size`, `mtime`, `etag`, `checksum`, `perms` (the `oc:permissions` string), `shared`, `children_etag` (the directory's etag when its children were last listed; NULL = never listed), `materialized`, `pin`, `meta_rev` (local counter), `change_seq`, `deleted` (tombstone) |
| `spaces` | `space_id` PK, `root_item_id`, `dav_url`, `folder_name` (the top-level name shown in Finder), `last_root_etag` |
| `meta` | `store_uuid`, `next_seq`, `schema_version` |

Indexes: `(parent_id, name)`, `(change_seq)`, `(space_id)`.

Rules:

- **Sync anchor** = `store_uuid` + `|` + sequence number. Every upsert or tombstone takes the next sequence number in the same transaction. An anchor with a foreign `store_uuid`, or older than the oldest retained tombstone, is answered with `NSFileProviderError.syncAnchorExpired` [apple], and the system re-enumerates. Nextcloud's anchors embed a store identity for the same reason [nc: `ChangeEnumeration.md`].
- **Change batches are served from the store, never from a live server walk.** The scanner writes rows first; `enumerateChanges` is then a pure query `change_seq > anchor ORDER BY change_seq LIMIT n`, so it is naturally resumable across enumerator instances and extension restarts. Nextcloud needed a separate persisted "change delivery buffer" because its scan and delivery were coupled [nc]; this design avoids the problem by construction.
- **`itemVersion`**: `contentVersion` = the best checksum from `oc:checksums` if present, else the etag. `metadataVersion` = etag + `:` + `meta_rev`. Using the checksum for content stops a metadata-only etag change from forcing a re-download. [unverified: whether oCIS changes a file's etag on rename or move; the checksum choice makes the answer irrelevant when checksums are present.]
- **Capabilities** come from `perms` via `RemotePermissions` (`src/common/remotepermissions.h:43-49`: W, D, N, V, C, K) [repo]: W → writing, D → deleting, N → renaming, V → reparenting, C/K → adding sub-items. Space root folders get reading and enumerating plus C/K only (no rename, move or delete). The domain root gets reading and enumerating only.

**Remote change detection** (`RemoteChangeScanner`):

1. Trigger: `SpacesManager::spaceChanged` (30 s poll of `/me/drives`), when `Space::eTag()` differs from `spaces.last_root_etag`. This is the same trigger `ETagWatcher` uses today (`src/gui/scheduling/etagwatcher.cpp:34-41`, `:88-103`) [repo].
2. Depth-1 PROPFIND on the space root. For each child whose etag differs from the stored row, update the row. Recurse only into directories that are **listed** (`children_etag` not NULL) and whose etag changed. An unlisted directory just gets its new etag: nobody has looked inside it.
3. Collect all listings of the pass, apply upserts first, then tombstone ids that were not seen in any listed directory. An id that reappears under another parent is therefore a move, not a delete plus create.
4. Commit, then call `signalEnumerator(for: .workingSet)` and for each changed container.

So the store only ever holds what the system has asked about, and a scan costs one PROPFIND per changed, listed directory.

**oCIS change feed.** oCIS has an SSE service ("Clients can subscribe to the /sse endpoint to be informed by the server when an event happens") [docs: https://doc.owncloud.com/ocis/7.3/deployment/services/s-list/sse.html]. I could not confirm the event list, payloads or whether events can be replayed after a reconnect, so it cannot be the source of truth. It could later replace the 30 s poll as a "scan now" trigger; the scanner would not change. Not in this plan.

### 2.4 Fit with the `Vfs` abstraction and `Folder`: does a File Provider folder run a `SyncEngine`?

**No engine runs. The feature is a `Vfs` plugin and a new `Vfs::Mode`, and a File Provider space is a regular `Folder` whose engine and journal exist but stay idle.**

- New mode `Vfs::MacFileProvider`, config string `macfileprovider`, plugin directory `src/plugins/vfs/mac`. The `Vfs` lifecycle already matches: asynchronous `startImpl()` plus `started()`/`error()` ↔ attach the space and make sure the domain exists; `stop()` ↔ detach; `unregisterFolder()` ↔ remove the space and, for the last one, the domain. `VfsSetupParams` already carries the `Account*` and the space's WebDAV URL (`src/common/vfs.h:44-93`) [repo].
- The engine-facing virtuals (`createPlaceholder`, `updateMetadata`, `needsMetadataUpdate`, `isDehydratedPlaceholder`, `statTypeVirtualFile`, `onFileStatusChanged`) are no-op stubs, as in the `off` plugin [recon]. They are never called because the engine never starts.
- One new virtual, `Vfs::usesSyncEngine()` (default `true`, `false` here), replaces mode comparisons at the few places that must skip engine machinery: `Folder::canSync()` (so `SyncScheduler` never picks the folder: it checks `canSync()` at `syncscheduler.cpp:161` and `:186` [repo]), the folder watcher, socket-API path registration, `Folder::startVfs`'s journal handling, and `FolderMan::addFolderFromScratch`.
- The local path is an **output** here. `Folder` reads it from a new `Vfs::filesystemRoot()` after `started()` and stores it in its definition: `<domain root>/<space folder name>/`.

Why keep `Folder` at all: `FolderMan::_folders[account][spaceId]`, the folder list model, settings persistence, "is this space synced", Space add/remove wiring and account removal all hang off `Folder`. A parallel object would need a second copy of each.

**A problem I am flagging, not fixing.** `Folder` hard-requires a journal and an engine: the constructor asserts all three injected objects (`src/gui/folder.cpp:93-116`) and `folder.cpp` references `_engine` 37 times and `_journal` 27 times [repo]. This plan gives a File Provider folder an unused journal file under `AppDataLocation` and an engine that is constructed and never started. That is deliberate: making both nullable touches about 60 sites in a class upstream is actively refactoring, and each one is a possible null dereference. The clean fix (a `Folder` that does not own an engine) is upstream's refactor to schedule. `FolderDefinition::absoluteJournalPath()` is `QDir(localPath()).filePath(_journalPath)` (`src/gui/folder.h:100`) [repo], which returns an absolute `_journalPath` unchanged, so pointing the journal outside the folder needs no change there.

| Rejected | Why |
|---|---|
| Nullable engine and journal in `Folder` | About 60 guarded sites, crash risk, large diff in upstream-owned code. |
| A separate `FileProviderFolder` class beside `Folder` | Duplicates FolderMan, model, settings and Space wiring. |
| Run the engine's remote half and replace only the local half | Discovery and propagation are built around local state at every step; there is no seam. |

### 2.5 One domain per account or per Space

**Chosen: one `NSFileProviderDomain` per account. Each synced Space is a top-level folder in it.** Domain identifier = account UUID. Each `VfsMac` (one per `Folder`) attaches its Space to the account's shared `DomainController`.

- A domain is one entry under Locations in the Finder sidebar and one directory in `~/Library/CloudStorage`. The client auto-adds every Space as a folder at account setup (`folderman.cpp:329-375`) [repo]; per-Space domains would give a user with twenty project spaces twenty sidebar entries. Nextcloud uses one domain per account [nc].
- It matches today's layout, `<sync root>/<Space name>/`.
- Cost: a routing layer (item id → Space) and a synthetic root. The root listing is the attached Spaces, answered from memory. Creating, renaming or deleting directly in the root is refused by capabilities and, if attempted anyway, by an error. oCIS ids are globally unique (`storage$space!node`), so one `items` table serves all Spaces of the account.
- "Stop syncing this Space" tombstones the Space's subtree and signals the working set; the domain stays.

Rejected: one domain per Space. It maps 1:1 onto `Folder` and is the simplest to build, but it is the wrong shape for Finder, and changing it later changes every user's paths. **This needs maintainer and product sign-off before Phase 1** (section 8).

### 2.6 Pin states, "always keep downloaded", "free up space"

`NSFileProviderContentPolicy` is available in Swift from macOS 13.0 with cases `inherited`, `downloadLazily`, `downloadLazilyAndEvictOnRemoteUpdate`, `downloadEagerlyAndKeepDownloaded` [apple: https://developer.apple.com/documentation/fileprovider/nsfileprovidercontentpolicy]. The deployment target is 14.4 (`CMakeLists.txt:8`) [repo], so it can be used unconditionally.

| ownCloud concept | File Provider mapping |
|---|---|
| `PinState::AlwaysLocal` ("always keep downloaded") | `items.pin = AlwaysLocal`, bump `meta_rev`, signal the working set. The item reports `contentPolicy = .downloadEagerlyAndKeepDownloaded`; children report `.inherited`. The plugin also calls `requestDownloadForItem(withIdentifier:requestedRange:)` to start at once. |
| `PinState::OnlineOnly` ("free up space") | An **action**, not a state: `evictItem(identifier:)` on the item, or on each materialised descendant from the store. Then `pin = Inherited`. File Provider has no persistent "keep dehydrated" attribute; an opened file is materialised again and the system evicts it under disk pressure. Eviction can fail with `nonEvictable`, `nonEvictableChildren` or `unsyncedEdits` [apple]; report the count of failures. |
| `PinState::Inherited` / `Unspecified` | `contentPolicy = .inherited`; the domain default is lazy download. |
| `Vfs::availability(path)` | Computed from `items.materialized` and `items.pin` over the subtree. |
| `materialized` flag | The extension's `materializedItemsDidChange` enumerates `enumeratorForMaterializedItems()` [apple] and sends the id set to the app in batches. |
| Finder menu | "Download Now" and "Remove Download" are system-provided. "Always Keep Downloaded" and its inverse are `NSExtensionFileProviderActions` entries handled by `NSFileProviderCustomAction`, with an `NSFileProviderDecorations` badge. Nextcloud's `Info.plist` shows the exact keys [nc]. |

The socket-API pin menu stays off (`socketApiPinStateActionsShown()` returns false), and File Provider paths are not registered with the Finder Sync extension.

### 2.7 Migration from non-VFS folders, and mode switching

- **Nothing is migrated automatically.** Existing folders keep `virtualFilesMode=off` and keep working. An update never moves data.
- **First release: the mode is chosen when a folder is created** (new-account wizard, add-Space wizard). On macOS virtual files are offered but **not preselected**, unless the theme forces them (`Theme::forceVirtualFilesOption`, `src/libsync/theme.h:380`) [repo].
- **Switching is remove plus add, never in place** (Phase 6). `Folder::changeVfsMode` (`folder.cpp:656-722`) assumes the same local path and deletes placeholder files directly [recon]; it must not run for this mode.
  - Off → File Provider: require an idle, fully synced folder; remove the classic folder and keep its files on disk; add the Space to the domain; tell the user the old directory is now an unsynced copy they can delete.
  - File Provider → Off: ask the extension whether anything is unsynced; detach the Space; create a classic folder at a path the user picks; full download.
- **Removing the last Space or the account** removes the domain with `DomainRemovalMode.preserveDirtyUserData` (macOS 12+; "Deletes the domain but keeps any items with unsynced, local changes") [apple: https://developer.apple.com/documentation/fileprovider/nsfileprovidermanager/domainremovalmode]. The call returns a URL; show it to the user if anything was preserved.
- `NSFileProviderManager.import(_:fromDirectoryAt:completionHandler:)` ("Creates a domain that takes ownership of on-disk data your app previously managed without a file provider") [apple] could adopt an existing `~/ownCloud` tree without re-downloading. It needs reconciliation in `createItem` with the `mayAlreadyExist` option. Not in this plan (section 9).

### 2.8 Build and packaging

| Question | Decision |
|---|---|
| Language of the extension | **Swift.** It is small, Apple's guidance and Nextcloud's code are Swift, and async/await fits "wait for the backend, then forward". The wire protocol is an Objective-C header so the Qt side stays `.mm`. **If upstream refuses Swift, the same design ports to Objective-C file for file**; nothing else in this plan changes. |
| Xcode project | A **new** project, `shell_integration/MacOSX/OwnCloudFileProvider/OwnCloudFileProvider.xcodeproj`. The Finder Sync project is `objectVersion = 46` [recon]; upgrading it to host Swift would churn an unrelated target. Use file-system-synchronised groups (Xcode 16+) so adding a source file does not edit `project.pbxproj`. CI runs Xcode 16 or newer (`macos-15`, `macos-26`) [recon]. |
| How CMake builds it | A custom target `mac_fileprovider` running `xcodebuild`, modelled on `shell_integration/MacOSX/CMakeLists.txt:15-27` [repo], with **its own `SYMROOT`** (Nextcloud documents races when two `xcodebuild` runs share one [nc]) and with `ARCHS=${CMAKE_OSX_ARCHITECTURES}`, `MARKETING_VERSION`, `CURRENT_PROJECT_VERSION`, the branding variables and the team prefix. A post-build step copies the `.appex` to `Contents/PlugIns/`. |
| Build switch | `option(BUILD_FILE_PROVIDER ...)`, APPLE only, default OFF until Phase 2 is done. When ON it appends `mac` to `VIRTUAL_FILE_SYSTEM_PLUGINS` (`CMakeLists.txt:134`) and adds the extension target. |
| App Group id | `${SOCKETAPI_TEAM_IDENTIFIER_PREFIX}${APPLICATION_REV_DOMAIN}`, e.g. `4AP2STM4H5.com.owncloud.desktopclient`. This is the expression the Finder Sync entitlements already use (`FinderSyncExt.entitlements:9`) [repo], and the macOS-only `<team identifier>.<group name>` format needs no registration on the developer site [apple: https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.application-groups]. Branded builds get their own id automatically. |
| Extension bundle id | `${APPLICATION_REV_DOMAIN}.FileProviderExt`. |
| Entitlements, extension | `com.apple.security.app-sandbox`, `com.apple.security.application-groups` = the group. No `network.client`: the extension makes no network calls. Nextcloud's has it because theirs does [nc]. |
| Entitlements, main app | New file. `com.apple.security.application-groups` = the group. The app stays unsandboxed. It has no entitlements file today [recon]. |
| `Info.plist`, extension | `NSExtensionPointIdentifier = com.apple.fileprovider-nonui`, `NSExtensionPrincipalClass`, `NSExtensionFileProviderDocumentGroup` = the group, `NSExtensionFileProviderSupportsEnumeration = true` (all four as in Nextcloud's [nc]); actions and decorations in Phase 4. |
| Team id | One team must sign both app and extension, and the prefix must equal it. The repo names two: `4AP2STM4H5` (`.craft.ini:59`) [repo] and `9B5WD74GWJ` (Xcode project and a code comment) [recon]. **Someone with release access must say which is live.** For the current local build the developer's own team is used (section 11.2); this question only matters for an upstream release. |
| Release signing and notarisation | Outside this repo, in the `owncloud/craft` blueprint. Needed there: sign the new `.appex` with its entitlements, then the app with its new entitlements and hardened runtime, inside-out and without `--deep` on the outer bundle, then notarise. The Finder Sync `.appex` already needs entitlement-preserving signing, so a mechanism must exist; extend it. |
| Local and CI signing | A CMake target `mac_sign_dev` that signs extension then app with the in-repo entitlements and `OC_CODESIGN_IDENTITY` (default `-`, ad hoc). Whether an ad-hoc signed extension can register a domain is the first question of Phase 0. The current local build signs with the developer's own Apple Development identity instead (section 11.2). |
| New dependencies | None. No Realm, no GRDB, no Swift packages. Linked system frameworks: FileProvider, Foundation, UniformTypeIdentifiers. |

---

## 3. Components

### 3.1 New files: VFS plugin (C++ / Objective-C++), `src/plugins/vfs/mac/`

| Path | Responsibility |
|---|---|
| `CMakeLists.txt` | Under `if(APPLE)`: OBJECT library `vfs_plugin_mac_static` (everything below except the factory), linking `libsync` and the FileProvider and Foundation frameworks; then `add_vfs_plugin(NAME macfileprovider SRC vfs_mac_plugin_factory.cpp LIBS vfs_plugin_mac_static)`. Mirrors `src/plugins/vfs/win/CMakeLists.txt`. The `NAME` must equal the mode string. |
| `vfs_mac_plugin_factory.cpp` | `DefaultPluginFactory<VfsMac>` with `Q_PLUGIN_METADATA(IID "org.owncloud.PluginFactory" FILE "vfspluginmetadata.json")`. |
| `vfs_mac.{h,cpp}` | `VfsMac : Vfs`. `mode()`, `usesSyncEngine()` = false, `filesystemRoot()`. `startImpl()` attaches this Space to the account's `DomainController` and emits `started()` or `error()`. `stop()` detaches. `unregisterFolder()` removes the Space. `setPinState` / `pinState` / `availability` go to the store and host. Engine-facing virtuals are stubs. Owns nothing else. |
| `domaincontroller.{h,cpp}` | One per account, shared by that account's `VfsMac` instances through a process-wide registry keyed by account UUID. Owns the `ItemStore`, the `FileProviderHost` and the map Space id → `SpaceBackend`. Adds the domain when the first Space attaches; removes it when the last one is unregistered. Implements `BackendService` by routing each request to a `SpaceBackend` (looked up by item id in the store) or answering for the synthetic root. Handles hello/version, disconnect on quit, reconnect on start, `notAuthenticated` while signed out. |
| `backendservice.h` | **The seam.** Pure C++/Qt interface with one method per protocol call (3.3), taking plain structs and a completion `std::function`. No Objective-C types. Tests call it directly. |
| `spacebackend.{h,cpp}` | The operations for one Space, on the `Account` and Space WebDAV URL from `VfsSetupParams`: list a directory (PROPFIND depth 1, upsert, set `children_etag`), item lookup, `fetchContents`, create, modify, delete. Resolves id → path by walking `parent_id`. |
| `itemstore.{h,cpp}` | Schema, migrations, upsert/tombstone with sequence numbers, `changesSince(anchor, container, limit)`, paging for listings, id → path, subtree queries, anchor encode/validate, tombstone pruning. Built on `SqlDatabase`/`SqlQuery`. |
| `remotelisting.{h,cpp}` | `RemoteListingJob`: a `PropfindJob` (exported, `src/libsync/networkjobs.h:74`) with the property list of `discoveryphase.cpp:279-290` [repo], parsed into `RemoteItem` structs **including the first entry** (the directory itself, which yields its `oc:id`). `DiscoverySingleDirectoryJob` drops that entry and is not exported (`discoveryphase.h:107`) [repo], so it is not reused. |
| `remotechangescanner.{h,cpp}` | The walk in 2.3. One scan per Space at a time; a trigger during a scan queues exactly one follow-up. |
| `transfermanager.{h,cpp}` | Owns running `GETFileJob` / `PUTFileJob` (later TUS) by transfer id. Progress, cancellation, a concurrency limit, a timeout, and checksum validation with `ValidateChecksumHeader` (`src/common/checksums.h:147`), following `vfs_win.cpp:420-507` [recon]. |
| `conflictpolicy.{h,cpp}` | Conflict file naming and the decision table in 4.7. |
| `fileproviderhost.h` | **The second seam.** C++ interface over the platform: `addDomain`, `removeDomain(mode)`, `domainRootPath`, `signalEnumerator(containerId)`, `evict(id)`, `requestDownload(id)`, `disconnect(reason)`, `reconnect`, `signalErrorResolved`, `connectBackend(BackendService*)`, plus `connected` / `disconnected` signals. |
| `fileproviderhost_mac.{h,mm}` | Real implementation: `NSFileProviderManager`, service lookup, `NSXPCConnection` setup, the Darwin-notification observer, the peer signing requirement. |
| `xpcbackendadapter_mac.{h,mm}` | Objective-C object exported on the connection. Implements `OCFPBackendProtocol`: converts arguments to the C++ structs, hops to the main thread, calls `BackendService`, converts results and errors (to `NSFileProviderErrorDomain` / `NSCocoaErrorDomain`), calls the reply block. Dups file descriptors out of `NSFileHandle`. |
| `test/CMakeLists.txt`, `test/test*.cpp` | Picked up automatically by `src/plugins/vfs/CMakeLists.txt:22-25` [repo]. See section 6. |

### 3.2 New files: extension (Swift), `shell_integration/MacOSX/OwnCloudFileProvider/`

| Path | Responsibility |
|---|---|
| `OwnCloudFileProvider.xcodeproj` | Targets: `FileProviderExt` (app extension) and `FileProviderExtTests` (XCTest). File-system-synchronised groups. |
| `Shared/OCFileProviderProtocol.h` | The wire contract (3.3), Objective-C. Imported by Swift through the bridging header and by the plugin's `.mm` files. **Single source of truth for both sides.** |
| `Shared/OCFileProviderKeys.h` | String constants for item dictionary keys, the service name, the bell name suffix, the protocol version. |
| `FileProviderExt/Extension.swift` | `NSFileProviderReplicatedExtension`: `init(domain:)`, `invalidate()`, `item(for:)`, `fetchContents`, `createItem`, `modifyItem`, `deleteItem`, `materializedItemsDidChange`, `pendingItemsDidChange` (no-op), `importDidFinish` (no-op). Each forwards through `BackendConnection`. |
| `FileProviderExt/Enumerator.swift` | `NSFileProviderEnumerator`: `enumerateItems`, `enumerateChanges`, `currentSyncAnchor`. Stateless: page tokens and anchors are opaque `Data` from the app. |
| `FileProviderExt/Item.swift` | `NSFileProviderItem` backed by the dictionary from the app: identifier, parent, filename, `contentType`, `capabilities`, `itemVersion`, size, dates, `isShared`, `contentPolicy`, and later decorations. |
| `FileProviderExt/BackendConnection.swift` | An actor holding the current `NSXPCConnection`. `withBackend { proxy in ... }` waits up to 10 s for a connection, ringing the bell once, else throws `serverUnreachable`. Clears on invalidation. |
| `FileProviderExt/ServiceSource.swift` | `NSFileProviderServiceSource` and `NSXPCListenerDelegate`: accepts the app's connection after the signing check, sets both interfaces, hands it to `BackendConnection`. Implements the small app-to-extension protocol (`transferProgress`, `terminate`). |
| `FileProviderExt/Transfers.swift` | Creates the temp file in `NSFileProviderManager.temporaryDirectoryURL()` [apple], opens the `FileHandle`, maps transfer ids to `Progress` objects, wires `Progress.cancellationHandler` to `cancelTransfer`. |
| `FileProviderExt/ErrorMapping.swift` | Fallback mapping for connection failures. Server-side errors arrive already mapped. |
| `FileProviderExt/Info.plist`, `FileProviderExt.entitlements`, `Bridging-Header.h` | As in 2.8. |
| `FileProviderExt/CustomActions.swift`, `Decorations.swift` (Phase 4) | `NSFileProviderCustomAction`, `NSFileProviderItemDecorating`. |
| `FileProviderExtTests/*.swift` | Section 6. |
| `shell_integration/MacOSX/OwnCloudFileProvider/CMakeLists.txt` | The `mac_fileprovider` custom target and the copy into `Contents/PlugIns/`. |

### 3.3 The wire protocol (`OCFileProviderProtocol.h`)

Items are `NSDictionary` with property-list values and fixed keys. Errors are `NSError`, already in the domain the extension must return. Every method has a reply block.

`OCFPBackendProtocol`: exported by the app, called by the extension.

| Method | Purpose |
|---|---|
| `hello(protocolVersion, domainIdentifier)` → ok, app version | Handshake. |
| `item(identifier)` → item | `item(for:)`. |
| `enumerateItems(container, page)` → items, next page | Directory listing or working set. |
| `currentSyncAnchor(container)` → anchor | |
| `enumerateChanges(container, anchor, limit)` → updated items, deleted ids, new anchor, moreComing | |
| `fetchContents(identifier, requestedVersion, destination: NSFileHandle, transferId)` → item | The app writes into the handle. |
| `createItem(template, fields, contents: NSFileHandle?, options, transferId)` → item | |
| `modifyItem(item, baseVersion, changedFields, contents: NSFileHandle?, options, transferId)` → item | |
| `deleteItem(identifier, baseVersion, recursive)` | |
| `cancelTransfer(transferId)` | |
| `materializedItemsChanged(identifiers, isLastBatch)` | |
| `performAction(actionIdentifier, itemIdentifiers)` | Phase 4. |

`OCFPExtensionProtocol`: exported by the extension, called by the app.

| Method | Purpose |
|---|---|
| `transferProgress(transferId, completed, total)` | Drives the extension's `Progress`. |
| `terminate(reason)` | Version mismatch: exit so the system starts the new binary. |

### 3.4 Existing files to modify

| Path:line | Change |
|---|---|
| `src/common/vfs.h:116` | Add `MacFileProvider` to `enum Mode`. |
| `src/common/vfs.h` (class `Vfs`, near `:151`) | Add `virtual bool usesSyncEngine() const { return true; }`, `virtual QString filesystemRoot() const` (default: `params().filesystemPath`), and a signal `backendStateChanged(BackendState)` with `enum BackendState { Idle, Busy, Offline, Error }`. |
| `src/common/vfs.h:44-93` | `VfsSetupParams`: add `folderId`, `spaceId`, `folderDisplayName`. The 2021 branch added a `uuid` here for the same reason [recon]. |
| `src/common/vfs.cpp:45-69` | `"macfileprovider"` in `modeFromString` and `enumToString`. |
| `src/common/vfs.cpp:226-236` | `bestAvailableVfsMode()`: return `MacFileProvider` when its plugin is available. |
| `src/common/vfs.cpp:141-172` | `wipeDehydratedVirtualFiles()`: return early when `!usesSyncEngine()`. It deletes files directly [recon]. |
| `src/libsync/putfilejob.h:28`, `propagateremotemove.h:25`, `propagateremotedelete.h:25` | Add `OWNCLOUDSYNC_EXPORT` to `PUTFileJob`, `MoveJob`, `DeleteJob`. They have none today [repo], and the plugin is a separate module. |
| `src/gui/folder.cpp:274-279` | `canSync()`: false when `!_vfs->usesSyncEngine()`. |
| `src/gui/folder.cpp:437-502` (`startVfs`) | Fill the new params. In the `started` handler, for this mode: take `filesystemRoot()` into the definition and save; skip the `-wal`/`-shm` marking, `registerFolderWatcher()` and the enqueue. Connect `backendStateChanged` to `setSyncState`. |
| `src/gui/folder.cpp:631-722` | `setVirtualFilesEnabled` / `changeVfsMode`: refuse when either side is `MacFileProvider` (Phase 6 adds remove-and-add). |
| `src/gui/folder.cpp` (`setSyncPaused`, near `:286`) | For this mode, forward to the plugin (Phase 4). |
| `src/gui/foldermanagement/folderbuilder.cpp:51-63` | No code change expected: the journal opens at the absolute path. Confirm in Phase 1. |
| `src/gui/folderman.cpp:1216-1246` (`addFolderFromScratch`) | For this mode: skip `prepareFolder`, `makeDbName` in the folder and `setupFavLink`; set the journal path to `<AppDataLocation>/fileprovider/<accountUuid>/<folderId>.journal.db`; leave the local path to the plugin. |
| `src/gui/folderman.cpp:329-375`, `:477` | Initial and later Space folders: skip `prepareFolder`/`setupFavLink`/`findGoodPathForNewSyncFolder` for this mode; replace the `Utility::isWindows()` test at `:477` [repo] with "the account's chosen mode". |
| `src/gui/folderman.cpp:819`, `:840-843` | Do not connect `SocketApi` status broadcasting for this mode. |
| `src/gui/folderman.cpp:1068-1129` | Path-validity checks: skip for this mode. |
| `src/gui/socketapi/socketapi.cpp:206`, `:301-314` | Do not send `REGISTER_PATH` for File Provider folders. |
| `src/gui/FoldersGui/accountfolderscontroller.cpp:126-138`, `:161`, `:224` | Generalise `== WindowsCfApi` [repo] to `!= Off`; hide "Manage subfolder sync" for this mode; hide the enable/disable action until Phase 6. |
| `src/gui/newaccountwizard/advancedsettingspagecontroller.cpp:179-184`, `:249` | `_vfsIsAvailable = best != Off`. On macOS the default stays "sync all" unless forced; selecting virtual files disables the local-folder picker. |
| `src/gui/folderwizard/folderwizard.cpp:94`, `:134`; `folderwizardselectivesync.cpp:44` | Generalise the `WindowsCfApi` comparisons [recon]; no local path page for this mode. |
| `src/gui/application.cpp:72-76` | Log line for the mac plugin. |
| `src/gui/accountmanager.cpp:352-372` | After the folders are removed, ask the plugin to remove the account's domain if it still exists (the logged-out case). |
| `src/gui/MacOSXBundleInfo.plist` | No change expected. |
| `CMakeLists.txt:134-138` | `BUILD_FILE_PROVIDER` option; append `mac` to the plugin list when ON. |
| `shell_integration/MacOSX/CMakeLists.txt` | `add_subdirectory(OwnCloudFileProvider)` when the option is ON. |
| `admin/osx/` (new `owncloud.entitlements.in`) | Main-app entitlements, configured with the group id. |
| `cmake/modules/` (new `OCMacDevSign.cmake`) | The `mac_sign_dev` target. |
| `test/CMakeLists.txt:77-86` | Nothing here; the plugin's own `test/` directory is used. |
| `.github/workflows/conan-build.yml:220-271`, `main.yml:38-42` | Turn the option ON in the macOS jobs once Phase 0 lands; add the Swift test step and, if Phase 0 allows, the integration step. |
| `changelog/unreleased/` | One entry per user-visible phase. |

---

## 4. Data flows

Notation: **ext** = extension, **app** = the plugin in the main app, **fpd** = `fileproviderd`.

### 4.1 Domain registration when an account or Space is added

1. The wizard result carries "use virtual files". `FolderMan::addFolderFromScratch` builds a `FolderDefinition` with mode `MacFileProvider`, a journal path under `AppDataLocation`, and no local path.
2. `Folder::startVfs` → `VfsMac::startImpl` → `DomainController::attachSpace(spaceId, davUrl, displayName)`.
3. First Space of the account: open or create `items.db`; `host->addDomain(accountUuid, displayName)` (`NSFileProviderManager.add`); `host->domainRootPath()` (`getUserVisibleURL(for: .rootContainer)`); `host->connectBackend(this)`.
4. Insert or reuse the `spaces` row, choosing a unique `folder_name`. Depth-0 PROPFIND on the Space root to learn its `oc:id` and etag; upsert the root row with `parent_id` = the root container.
5. `signalEnumerator(.rootContainer)` and `(.workingSet)`. `VfsMac` emits `started()`; `Folder` stores `<domain root>/<folder_name>/` as its path and saves.
6. Failure at any step → `error(message)` → the folder shows `SetupError`, exactly as today (`folder.cpp:494-498`).

On later app starts, step 3 finds the domain present (`getDomainsWithCompletionHandler`) and only reconnects. A domain whose account no longer exists in the config is removed at start.

### 4.2 Initial enumeration

1. The user opens the domain in Finder. fpd asks ext for an enumerator for `.rootContainer` and calls `enumerateItems`.
2. ext → app `enumerateItems(root, firstPage)`. The app answers from `spaces` with the Space root items. No network.
3. The user opens a Space or a subfolder. ext → app `enumerateItems(folderId, firstPage)`.
4. `SpaceBackend` resolves the path, runs `RemoteListingJob`, upserts the children in one transaction, sets `children_etag`, and returns the first page with a page token. Later pages come from the store.
5. fpd creates dataless files and folders. Nothing is downloaded.

The working-set enumerator returns every non-deleted row of the store, paged. That is exactly the set the system has been told about.

### 4.3 Remote change → `enumerateChanges`

1. `SpacesManager` refresh delivers a new Space etag. `DomainController` starts `RemoteChangeScanner` for that Space.
2. The scanner walks changed, listed directories and commits the row changes, each with a new sequence number.
3. The app calls `signalEnumerator(.workingSet)` and for each changed container.
4. fpd → ext `enumerateChanges(workingSet, anchor)` → app → store query → updated items, deleted ids, new anchor, `moreComing`.
5. fpd applies it: renames, moves, deletes; for a materialised file with a new `contentVersion` it re-fetches or marks the file stale according to its content policy.
6. A PROPFIND failure in the middle of a scan leaves `last_root_etag` unchanged, so the next poll retries. Changes already committed are still delivered.

### 4.4 The user opens a file (`fetchContents`)

1. fpd → ext `fetchContents(for: id, version:, request:)`. ext creates a temp file, opens a write handle, creates a `Progress`, and calls app `fetchContents(id, version, handle, transferId)`.
2. The adapter dups the descriptor and hops to the main thread. `SpaceBackend` resolves id → path and starts a `GETFileJob` on the Space URL writing to a `QFile` on the descriptor, as `vfs_win.cpp:264-278` does for Windows [repo].
3. Progress goes back as `transferProgress`. If the user cancels, ext calls `cancelTransfer` and the job is aborted.
4. On success: validate the checksum, update the row (etag, size, mtime, checksum), reply with the fresh item. ext closes the handle and completes with the URL and the item.
5. Errors: 404 → tombstone the row, reply `noSuchItem`, signal the parent. Size or etag differs from the row → update the row and still succeed, returning the new version (the Windows plugin restarts hydration in this case, `vfs_win.cpp:282-364` [recon]; File Provider accepts a newer version in the reply). Checksum mismatch → `cannotSynchronize`. Offline → `serverUnreachable`. Signed out → `notAuthenticated`.

### 4.5 Local create, edit, rename, move, delete → server

All arrive as ext → app calls. The app replies only when the server has confirmed. fpd keeps the pending state and shows the upload badge.

| Local action | Call | Server operation | Reply |
|---|---|---|---|
| New folder | `createItem`, folder | `MkColJob`; id from the `OC-FileId` reply header (`propagateremotemkdir.cpp:110` [recon]), else depth-0 PROPFIND | New row, new item |
| New file | `createItem`, contents handle | Phase 3: `PUTFileJob` with `X-OC-Mtime` and no `If-Match`, as `propagateuploadcommon.cpp:314-319` [repo]. Phase 5: TUS when the server offers it | Row from the reply headers or a depth-0 PROPFIND |
| Edit | `modifyItem`, `.contents` | PUT with `If-Match: "<base etag>"` (`propagateuploadcommon.cpp:321-326` [repo]) | Updated row. 412 → section 4.7 |
| Rename or move | `modifyItem`, `.filename` / `.parentItemIdentifier` | `MoveJob`. Moves between Spaces are refused (capabilities; `cannotSynchronize` if attempted) | Updated row |
| Timestamp only | `modifyItem`, `.contentModificationDate` | None. The client has no PROPPATCH job [repo: none in `networkjobs.h`]. Accept locally; the mtime reaches the server with the next content upload (`X-OC-Mtime`) | Row |
| Delete | `deleteItem` | `DeleteJob`. 404 counts as success | Tombstone |
| Name the server refuses, or a locally ignored name (`.DS_Store`, Office lock files, the exclude list) | `createItem` | None | `NSFileProviderError.excludedFromSync` [apple], so the file stays local-only |

After each success the parent directory's stored etag is stale. The next scan sees the Space etag change (caused by our own write), walks, finds rows that already match, and emits nothing.

### 4.6 Eviction and pinning

- **Free up space** (Finder "Remove Download", or the client UI): fpd evicts and calls `materializedItemsDidChange`; ext enumerates the materialised set and sends it; the app updates `materialized`. From the client UI the app calls `host->evict(id)` first.
- **Always keep downloaded**: the Finder custom action → ext `performAction` → app sets `pin`, bumps `meta_rev`, signals the working set, calls `requestDownload`. fpd re-reads the item, sees `.downloadEagerlyAndKeepDownloaded`, downloads, and keeps it current after remote changes.
- **Remote change to a non-pinned downloaded file**: governed by the content policy. Phase 4 decides between `downloadLazily` and `downloadLazilyAndEvictOnRemoteUpdate` as the domain default after testing what each does to a file an application has open.

### 4.7 Conflicts

| Situation | Handling |
|---|---|
| Edit upload gets 412 (server version is not the base) | Upload the local content as a new sibling named with the client's existing conflict pattern (`Utility::makeConflictFileName`, so server and classic client agree). Then reply to `modifyItem` with the **server's current item** for the original id. Its `contentVersion` differs from what was uploaded, so fpd replaces the local content with the server version. The conflict copy arrives as a new item through the working set. No data is lost and both sides converge. |
| `modifyItem` has the `failOnConflict` option [apple: "An option to fail an upload in the event of a version conflict"] | Reply with `localVersionConflictingWithServer` [apple] instead of making a copy. Needs `NSExtensionFileProviderSupportsFailingUploadOnConflict` in `Info.plist` (Nextcloud sets it [nc]). |
| `createItem` name collision (the server has that name) | With `mayAlreadyExist`, or when size and checksum match: adopt the server item and reply with it. Otherwise reply `filenameCollision` [apple]; fpd renames the local item and retries. |
| Delete of something changed remotely since `baseVersion` | Folder: delete, as the classic client does. File with a different etag: reply `deletionRejected` [apple] with the current item, so the newer server version reappears locally. |
| Edit of something deleted remotely | PUT returns 404 or 409: re-create the item under its parent if the parent still exists (same as a new file), else reply `noSuchItem`. |
| Case-only or Unicode-normalisation clash | The server is case-sensitive, APFS usually is not. On listing, the second of two clashing names is withheld and reported in the client's "not synced" list. Nextcloud documents the same problem class (`UnicodePathNormalization.md`) [nc]. |

### 4.8 Logout, pause, quit, account removal

| Event | Flow |
|---|---|
| Token refresh fails, or the user signs out | `DomainController` observes the account state; every request replies `notAuthenticated`; the scanner stops; `host->disconnect("Signed out of <server>")`. On sign-in: `reconnect`, `signalErrorResolved`, forced scan. |
| A Space is paused (Phase 4) | Its requests reply `serverUnreachable`; its scanner stops. |
| App quits | `Folder::~Folder` → `Vfs::stop()` (`folder.cpp:176` [recon]). On the last detach: cancel transfers, `host->disconnect("<App> is not running")`, close the store. |
| A Space folder is removed | `Folder::wipeForRemoval` → `stop()` + `unregisterFolder()` (`folder.cpp:801-802` [repo]). Tombstone the subtree, delete the `spaces` row, signal. The unused journal file is deleted by the existing code. |
| The last Space or the account is removed | As above, then `host->removeDomain(preserveDirtyUserData)`, show the preserved-data location if any, delete `items.db`. The existing credential wipe in `AccountManager::deleteAccount` (`accountmanager.cpp:376-377` [repo]) is unchanged. |
| The server removes a Space | `SpacesManager::spacesRemoved` → FolderMan removes the folder → same as "Space folder removed". |

---

## 5. Auth, security, sandbox, entitlements

- **Tokens stay in the main app.** No access token, refresh token, client secret, server URL or certificate is sent to the extension or written to the App Group container. The extension is not a keychain client. There is still exactly one refresher, so the rotation hazard does not arise.
- **The extension is a pure forwarder** with the smallest possible sandbox: App Sandbox plus the App Group. No network entitlement, no file-access entitlements. It touches only files File Provider hands it and its own temp directory.
- **The XPC surface is the security boundary.** Both ends pin the peer's code signature (team and bundle id). The app treats every argument as untrusted: identifiers must exist in the store for that domain; the app never accepts a path; file access is only through the passed descriptor; the transfer id is an opaque token the app issued. The app additionally checks that a destination descriptor is a regular file opened for writing.
- **Main-app entitlements** are new: the App Group only. The app stays unsandboxed and keeps hardened runtime as today. [unverified: that the host app needs the group entitlement to manage domains; Nextcloud's app has it [nc], and Phase 0 confirms.]
- **macOS 15 group-container protection** [unverified, forum reports only]: an app that touches a group container it is not entitled to triggers a privacy prompt. This design does not use the group container for data, and both binaries carry the entitlement with a team-prefixed id.
- **Translocation**: File Provider refuses an app run from a quarantined location (`NSFileProviderError.providerTranslocated`, "disabled by Gatekeeper's restrictions") [apple]. The plugin reports this as a setup error telling the user to move the app to `/Applications`.
- **Local data at rest**: the item store has names, sizes and etags, like today's journal; it sits in the user's Application Support with user-only permissions. Downloaded content sits in system-managed storage under `~/Library/CloudStorage`.
- **Logging**: the extension logs through `os_log` with identifiers and names marked private; the app side uses the existing `Q_LOGGING_CATEGORY` pattern (`plugins.vfs.mac.*`).

---

## 6. Testing strategy

### What must be pinned down, and where

| Level | Target | What it pins | Runs in CI |
|---|---|---|---|
| C++ unit | `ItemStore` | Sequence numbers are strictly increasing; `changesSince` paging and `moreComing`; tombstones; move = update, not delete plus create; id → path; anchor from another store or older than the prune horizon is "expired"; schema migration | Yes (macOS jobs) |
| C++ unit | `RemoteChangeScanner` with `FakeAM` | Only listed directories are walked; one PROPFIND per changed listed directory; remote add / edit / rename / move / delete each produce the right row changes; a failed PROPFIND leaves `last_root_etag` untouched and loses nothing already committed; our own upload produces no change events | Yes |
| C++ unit | `SpaceBackend` + `TransferManager` with `FakeAM` and `FakeFileProviderHost` | `fetchContents` writes the right bytes to a descriptor; 404, size change, checksum mismatch, cancel, timeout; create / modify / delete map to the right requests and headers (`If-Match` only on edits); every row of the conflict table in 4.7; error → `NSFileProviderError` code mapping (as an enum, checked without Cocoa) | Yes |
| C++ unit | `DomainController` with `FakeFileProviderHost` | Domain added on first attach and removed on last unregister; root listing; routing by id; cross-Space move refused; signed-out and paused replies; version-mismatch handshake; disconnect on quit | Yes |
| C++ unit | `VfsMac` through `VfsPluginManager` | Plugin loads; `started()` / `error()`; pin state and availability from the store | Yes |
| C++ regression | `testfolderman`, plus one new test | A `MacFileProvider` folder is never scheduled, never gets a folder watcher, never registers a socket-API path, saves and reloads its mode and path, and is removed cleanly. Existing modes behave as before | Yes |
| Swift unit (XCTest) | `Item`, `Enumerator`, `BackendConnection` with a mock `OCFPBackendProtocol` | Dictionary → `NSFileProviderItem` (capabilities, versions, content policy); observer calls for pages and change batches; the wait-ring-timeout behaviour of `BackendConnection`; `Progress` cancellation calls `cancelTransfer` | Yes (`xcodebuild test`, no signing needed) |
| Integration | A test host app, `test/fileprovider/host/`: a minimal Qt app bundle that embeds the same `.appex` and runs a real `DomainController` against `FakeAM` | The real chain fpd → extension → XPC → backend: add domain, list (`ls` on the CloudStorage path), read a file (triggers `fetchContents`), write a file, rename, delete, remote change appears, evict, remove domain | Only if Phase 0 shows a CI-signable extension can register a domain. Otherwise a documented local and pre-release run |
| Manual matrix | Release checklist | Finder copy/move/duplicate, Quick Look, Office and iWork safe-save, open-while-updating, 4 GB+ file, sleep/wake, network loss mid-transfer, app quit mid-transfer, app update with the old extension still running, two accounts, branded build | No |

### The seams

- `BackendService` (C++): everything behind it is Qt and is driven directly by tests. Nothing in a test needs a running extension.
- `FileProviderHost` (C++): `FakeFileProviderHost` records calls (`signalEnumerator`, `evict`, ...) and lets a test simulate connect and disconnect.
- `OCFPBackendProtocol` (Objective-C): the Swift tests mock it.

### Reuse of the existing test infrastructure

- `FakeAM`, `FakeCredentials`, `FileInfo` and the remote modifier (`test/testutils/syncenginetestutils.h:496`, `:527`) and `createDummyAccountWithFileSupport(FileInfo)` (`:44`) [repo] give an `Account` backed by an in-memory WebDAV server **without** a `FakeFolder`. That is what the plugin tests use.
- `FakeFolder` is **not** used: it needs a sync root the test writes into directly, which a File Provider domain cannot be [recon].
- The twelve data-driven sync tests that add `Vfs::WindowsCfApi` rows [recon] do **not** get a mac row: they test the engine, which this mode does not run.
- The behaviour list in `test/testwinvfs.cpp` (hydration with a remote size change, 404, pin persistence across remote changes, conflicts, rename cases) [recon] is the checklist for the `SpaceBackend` tests.
- `FakeAM` may need PROPFIND to return `oc:checksums` and the first (self) entry with an `oc:id`, and PUT to honour `If-Match`. Check in Phase 1 and extend the fake if not.

### CI changes

1. Phase 0: macOS jobs build with `BUILD_FILE_PROVIDER=ON`; `xcodebuild` builds the extension for the job's architecture.
2. Phase 1 onward: the plugin tests run inside the existing `ctest` step.
3. Phase 2: add `xcodebuild test -scheme FileProviderExtTests`.
4. Phase 2, conditional: the integration host, on `macos-26` only.
5. GUI tests stay Linux-only [recon]; nothing is added there.

---

## 7. Build sequence

Sizes are relative: S = 1, M = 3, L = 5, XL = 8. Total about 30 units, of which the read-only MVP (Phases 0 to 2) is 14.

### Phase 0: prove the platform assumptions (M) `[ordered]`, blocks everything

Build, outside the plugin structure if quicker, the smallest thing that answers the open platform questions:

- Set up the local dev identity and signing from section 11 first (`branding/OEM.cmake`, `SOCKETAPI_TEAM_IDENTIFIER_PREFIX`, an Apple Development certificate), so every Phase 0 result is from a build that can sit beside an installed ownCloud client.
- New Xcode project with an empty replicated extension; CMake target; `.appex` in the bundle; `mac_sign_dev` with `OC_CODESIGN_IDENTITY` and `DEVELOPMENT_TEAM` passed through.
- A debug-only code path in the app that adds one domain with a hard-coded root listing of two items, dials the service, and completes a `hello` round trip in both directions.
- Questions to answer and write down: Can an ad-hoc signed build register a domain, or is an Apple Development identity required, and does a free personal team suffice? Does the unsandboxed app need the group entitlement? Does the service lookup work immediately after `add`? Does the bell (Darwin notification from the sandbox) arrive? Does `NSFileHandle` passing work in both directions, and can the app write to a handle opened in the extension's temp directory? Does `setCodeSigningRequirement` work with Developer ID? What does Finder show after `disconnect`? Can a GitHub macOS runner do any of this?

**Exit:** a signed dev build shows the domain in Finder with two placeholder items; the XPC round trip is logged in both directions; the answers are recorded in the PR; CI builds the extension. If the service route is unreliable, switch 2.2 to the Unix-socket fallback now, before any protocol code exists.

### Phase 1: core plumbing (M) `[ordered]` after 0

Three tracks, parallel-safe with each other once the two headers in track A are merged:

- **A. Contracts** `[ordered, first]`: `OCFileProviderProtocol.h`, `OCFileProviderKeys.h`, `backendservice.h`, `fileproviderhost.h`, and the `ItemStore` schema as a header. These are the files every later track depends on; changes to them after this point go through one owner.
- **B. Core and GUI tolerance** `[parallel-safe]` (owns `src/common/vfs.*`, `src/gui/folder.*`, `src/gui/folderman.cpp`, `folderbuilder.cpp`, `socketapi.cpp`, the three export macros): the new mode, `usesSyncEngine()`, `filesystemRoot()`, params, and every "skip engine machinery" site in 3.4. Plugin skeleton whose `startImpl` emits `started()` with a fake path.
- **C. Store and fakes** `[parallel-safe]` (owns `src/plugins/vfs/mac/itemstore.*`, `test/`): `ItemStore` with its tests; `FakeFileProviderHost`; the `FakeAM` extensions.

**Exit:** with the option ON, a folder can be created in mode `macfileprovider` (through a debug switch), appears in the GUI as idle, is never scheduled, survives restart, and is removed cleanly. `ItemStore` tests pass. All existing tests pass on all platforms with the option OFF and ON.

### Phase 2: read-only browse and download, the MVP (XL) `[ordered]` after 1

I agree with the suggested slice. Read-only is a real product ("browse everything, download on demand") and exercises every risky layer: signing, XPC, enumeration, anchors, transfers. Items report read-only capabilities, so Finder itself blocks edits.

- **D. Extension** `[parallel-safe]` (owns `shell_integration/MacOSX/OwnCloudFileProvider/FileProviderExt/**`): `Extension`, `Enumerator`, `Item`, `BackendConnection`, `ServiceSource`, `Transfers`, Swift tests. `createItem` / `modifyItem` / `deleteItem` reply "not permitted".
- **E. Backend read path** `[parallel-safe]` (owns `spacebackend.*`, `remotelisting.*`, `remotechangescanner.*`, `transfermanager.*`, `domaincontroller.*`): listing, item lookup, changes, `fetchContents` with checksum validation, the scanner, the synthetic root, and their tests.
- **F. Host and adapter** `[parallel-safe]` (owns `fileproviderhost_mac.*`, `xpcbackendadapter_mac.*`): the real `NSFileProviderManager` and XPC glue, replacing the Phase 0 spike code.
- **G. Opt-in UI** `[parallel-safe]` (owns `src/gui/newaccountwizard/**`, `src/gui/folderwizard/**`, `accountfolderscontroller.cpp`): the generalised gating, behind the build option.
- **H. Integration** `[ordered]` after D, E, F: wire together, integration host, fix what the real system does differently.

**Exit:** on a signed build against a real oCIS: add an account with virtual files; all Spaces appear under one Finder location; folders list on demand; opening a file downloads and verifies it; a file added, changed, renamed, moved or deleted on the server shows up within one poll interval plus scan time; quitting the app leaves downloaded files readable and shows the "not running" state; relaunching recovers without user action. `BUILD_FILE_PROVIDER` can default to ON for development builds.

### Phase 3: write path (L) `[ordered]` after 2

- **I. Backend writes** `[parallel-safe]` (owns `spacebackend.*` write methods, `conflictpolicy.*`, tests): MKCOL, PUT, MOVE, DELETE, the conflict table, quota and name errors, the ignore list.
- **J. Extension writes** `[parallel-safe]` (owns `Extension.swift` write methods, `Transfers.swift` upload side): forward create / modify / delete with handles and options; real capabilities from `perms`.

**Exit:** create, edit, rename, move and delete from Finder and from applications reach the server; every row of the conflict table has a passing test; safe-save by TextEdit, Pages and Word round-trips without leaving temp files on the server; a file larger than available quota fails with the quota error.

### Phase 4: pinning, eviction, status, lifecycle (L) `[ordered]` after 3; K and L `[parallel-safe]`

- **K. Pinning** (extension `CustomActions`, `Decorations`, `Info.plist`; backend pin and materialised tracking; `VfsMac::setPinState` / `availability`).
- **L. Status and lifecycle** (`backendStateChanged` → folder status and progress in the GUI; pause; sign-out and sign-in; quit and relaunch; "not synced" reporting for excluded and clashing names).

**Exit:** "Always Keep Downloaded" pins and badges; "Remove Download" frees space and the client's availability reflects it; the folder row shows idle, busy with a count, offline and error; pause, sign-out, sign-in, quit and relaunch each behave as in 4.8.

### Phase 5: resumable uploads (M) `[parallel-safe]` with Phase 4 after 3

Extract the TUS sequence from `PropagateUploadFileTUS` (`src/libsync/propagateuploadtus.cpp:72-284` [recon]) into a standalone `TusUploadJob` in libsync that needs only an `Account`, a URL, a `QIODevice` and headers, and make `PropagateUploadFileTUS` use it, so there is one implementation. Persist upload offsets in the item store so an interrupted upload resumes. Add download resume through `GETFileJob`'s range support.

**Exit:** a 5 GB upload survives a network drop and an app restart without starting over; the existing upload tests still pass unchanged.

### Phase 6: switching, release, polish (M, plus external work) `[ordered]` after 4

- Remove-and-add mode switching with the confirmations in 2.7; dirty-data check before removal.
- `owncloud/craft` blueprint: sign the new `.appex` and the app with entitlements, notarise. Branded build check (`branded-client.yml`).
- Sparkle update path with the extension running; translocation message; documentation; changelog.
- Decide the default for new accounts.

**Exit:** a notarised, Developer-ID-signed build installs on a clean Mac, passes the manual matrix, updates from the previous release without losing a domain, and a branded build produces distinct group, bundle and domain identifiers.

### Ordering summary

```
0 -> 1A -> { 1B | 1C } -> { 2D | 2E | 2F | 2G } -> 2H -> { 3I | 3J } -> { 4K | 4L | 5 } -> 6
```

---

## 8. Risks, open questions, decisions needed

### Risks: what could make this design wrong

| # | Risk | Likelihood / impact | Mitigation |
|---|---|---|---|
| 1 | **Signing for development and CI.** If File Provider refuses ad-hoc signed extensions, every contributor needs an Apple developer identity and CI cannot run the integration test | Medium / high for upstream adoption | Phase 0 answers it first. The plugin and its tests do not need a signed build either way |
| 2 | **Dependence on the running app** is judged unacceptable by product | Low to medium / high | The protocol keeps transfers as single calls so option C can replace them; enumeration could later be served from a read-only snapshot. Decide before Phase 2 |
| 3 | **XPC through the File Provider service is unreliable** (lookup fails after `add`, bell blocked by the sandbox, connection dropped when the system recycles the extension) | Medium / medium | Phase 0 test; eager dial plus re-dial timer; Unix-socket fallback decided in Phase 0 |
| 4 | **All backend work runs on the GUI thread.** Listing a 50,000-entry directory or many concurrent transfers could stall the UI | Medium / medium | Windows hydration already runs there. Batch store writes in one transaction, cap concurrent transfers, measure in Phase 2. `DomainController` has no GUI dependency, so it can move to a worker thread with its own access manager later if needed |
| 5 | **`Folder` with an idle engine** has side effects I did not find (something that starts a sync or touches the path outside `canSync()`) | Medium / medium | The Phase 1 regression test; grep-level audit of the 10 external `syncEngine()` users [repo count]; the path does not exist until the domain is up, so stray disk access fails loudly rather than silently |
| 6 | **Etag semantics.** If a directory's etag does not change for every descendant change on some server, the scanner misses changes | Low on oCIS / high | Same assumption as today's `ETagWatcher`. Add a slow periodic re-list of listed directories as a safety net in Phase 4 |
| 7 | **Per-account domain routing** is more code than per-Space | Certain / low | Isolated in `DomainController`; covered by its tests |
| 8 | **System behaviour I could not verify from documentation**: recursion of `evictItem` on folders, what an eager content policy does without `requestDownload`, how a returned item with a different version is treated in `modifyItem`, per-member availability | Medium / medium | Each is exercised in the phase that depends on it; the conflict flow in 4.7 has a fallback (`failOnConflict` path) |
| 9 | **Two team identifiers in the tree**; release signing lives in another repository | Certain / blocks release, not development | Decision 3 below; start the Craft change during Phase 2 |
| 10 | **Upstream rejects Swift, a second Xcode project, or the feature's shape** | Unknown / high | Raise an RFC issue upstream with section 1 and 2 before Phase 1 |
| 11 | **Version skew after an update**: old extension, new app | Certain to occur / low once handled | `hello` version check and `terminate` |
| 12 | **Case and normalisation clashes, illegal names, very long paths** produce items that cannot be shown | Certain to occur / low | Withhold and report (4.7); add cases from Nextcloud's issue history to the test list |

### Stale or inconsistent things found along the way (not fixed here)

- `.craft.ini:19` pins `QtVersion = 6.8.3` while the brief says the client builds on Qt 6.12.1 [repo]. One of them is out of date.
- `socketapi.cpp:136-139` says the main app belongs to an App Group; it has no entitlements [recon].
- `advancedsettingspagecontroller.cpp:226-231`: the APFS check sets a message but appears not to return false [recon].
- `win/vfs_win_plugin_factory.cpp` still names its class `SuffixVfsPluginFactory` [recon].

### Decisions needed

| # | Decision | Who | Needed by | My recommendation |
|---|---|---|---|---|
| 1 | Is "works only while the app is running" acceptable for the first release? | Product / maintainers | Before Phase 1 | Yes |
| 2 | One domain per account (Spaces as folders) or one per Space? | Product / maintainers | Before Phase 1 | Per account |
| 3 | Which Apple team id signs releases, `4AP2STM4H5` or `9B5WD74GWJ`? Can the Craft blueprint sign two entitlement sets and who changes it? | Release engineering | Only if proposed upstream (Phase 6) | Local build: the developer's own team (section 11.2) |
| 4 | Is Swift acceptable upstream, in a new Xcode project? | Upstream maintainers | Before Phase 0 code is proposed upstream | Swift; Objective-C is a drop-in fallback |
| 5 | App Group id = `${SOCKETAPI_TEAM_IDENTIFIER_PREFIX}${APPLICATION_REV_DOMAIN}`, shared with Finder Sync? Rename the CMake variable to something neutral? | Maintainers | Phase 0 | Reuse the id; leave the variable name |
| 6 | Domain display name (it becomes the CloudStorage directory name and is awkward to change later): server host, user@host, or the theme's app name only? | Product | Phase 2 | `<user display name> – <host>` |
| 7 | Default for new macOS accounts: virtual files preselected or opt-in? | Product | Phase 6 | Opt-in for the first release |
| 8 | What happens to the Finder Sync extension? It stays for classic folders; it is not used inside the domain | Maintainers | Phase 4 | Keep it unchanged |
| 9 | Should local development require an Apple developer account if ad-hoc signing does not work? | Maintainers | After Phase 0 | Accept it; keep the option OFF by default in plain developer builds. Answered for the current developer: a paid account is available |

---

## 9. Deliberately not doing

- **Automatic migration** of existing sync folders, and `NSFileProviderManager.import(_:fromDirectoryAt:)`.
- **Transfers inside the extension** (`NSURLSession`, background sessions) and any credential sharing (keychain access groups, tokens over XPC).
- **SSE or any push channel** from oCIS; the 30 s poll stays.
- **Syncing the Trash** (`supportsSyncingTrash` stays off; deletes go to the server's own trash).
- **Thumbnails** (`NSFileProviderThumbnailing`), **partial or incremental content fetching**, **search**.
- **A File Provider UI extension** (sharing dialogs, sign-in sheets inside Finder). Nextcloud ships one [nc]; this plan uses plain menu actions only.
- **Known-folder sync** (Desktop and Documents), **external-volume domains**.
- **Server-side locks**, file versions, private-link actions in Finder.
- **Refactoring `Folder` to not own an engine**, renaming `SOCKETAPI_TEAM_IDENTIFIER_PREFIX`, replacing the Finder Sync `NSConnection`, fixing the stale items listed in section 8.
- **A sandboxed main app or Mac App Store distribution.**
- **File Provider on iOS.**
- **macOS GUI tests in CI.**
- **Uploading packages, symbolic links and other non-regular files.** They fail locally with `excludedFromSync` and stay on the Mac (W3-C rulings).
- **Download resume.** The extension hands a fresh temp file to every `fetchContents`, so an interrupted download starts over. Upload resume (TUS) is in scope (W5-B).
- **Mixed accounts.** An account uses the File Provider for all its Spaces or for none; no per-Space choice.
- **Progress display for the backend's Busy state.** The folder row maps Busy to success; Finder shows transfer progress.
- **Automatic cleanup of orphaned domains** (a domain whose account is gone from the configuration).

---

## 10. Rejected alternatives, in one place

| Alternative | Reason |
|---|---|
| Extension talks to the server itself (Nextcloud's model) | Refresh-token rotation logs the user out with two refreshers; no shared keychain; second network stack |
| Hybrid: app hands access tokens to the extension | Still needs the app; duplicates TUS, checksums, proxy and CA handling in Swift; left possible by the protocol |
| Headless helper process as the backend | Credentials and login are in the GUI library; it would be a second refresher |
| Point the `SyncEngine` at the domain directory | Its scans force downloads and its writes come back as user edits; journal inside the root |
| Reuse `SyncJournalDb` as the item store | Path-keyed, exclusive lock, no change sequence or tombstones |
| Reuse the discovery phase for remote changes | Built as a local/remote/db merge; no remote-only seam |
| Bypass `Folder` with a parallel class | Duplicates FolderMan, model, settings and Space wiring |
| Make `Folder`'s engine and journal nullable | About 60 guarded sites in upstream-owned code |
| One domain per Space | One Finder sidebar entry per Space; paths cannot be changed later without re-registering |
| Unix socket in the group container | Path-length limit, no descriptor passing through Qt, hand-built peer check; kept as fallback |
| Named Mach service or launchd-registered listener | Needs an extra login item or launch agent |
| Objective-C extension | Viable and convention-consistent; Swift preferred for clarity; kept as the fallback if upstream objects |
| Add the target to the existing Finder Sync Xcode project | Old project format; would churn an unrelated target and share a build directory |
| Building the `.appex` with plain CMake targets | Swift needs the Ninja or Xcode generator and hand-rolled bundle layout; `xcodebuild` is the repo's existing convention |
| In-place `changeVfsMode` | Assumes the same path and deletes placeholders directly |

---

## 11. Local development build with its own app ID

Goal for now: a private build to test on this Mac, against a local oCIS server, signed with the developer's own paid Apple Developer team. It must not collide with an official ownCloud client installed on the same machine. Release signing for upstream (decision 3, Phase 6) is deferred.

### 11.1 Give the build its own identity: a gitignored `branding/` theme

This mechanism exists today [repo]:

- If `branding/` exists at the repository root, `THEME.cmake:16-17` uses it as `OEM_THEME_DIR`. If it contains an `OEM.cmake`, `THEME.cmake:23-24` includes that instead of `OWNCLOUD.cmake`.
- `/branding/` is in `.gitignore:1`, so the dev identity is never committed.
- The identity variables are plain `set()` calls in `OWNCLOUD.cmake:1-13`, not cache variables, so passing `-D` on the command line does not override them. The theme directory is the supported way to change them.

The identity variables and what each one controls [repo]:

| Variable | Stock value | Dev value (example) | What it controls |
|---|---|---|---|
| `APPLICATION_REV_DOMAIN` | `com.owncloud.desktopclient` | `com.example.owncloud-dev`; use a reverse domain you control | App `CFBundleIdentifier` (`src/gui/MacOSXBundleInfo.plist:13-14`); `Theme::orgDomainName()` (`src/libsync/theme.cpp:53-55`), which names the Finder Sync Mach service (`src/gui/guiutility_mac.mm:53-59`) and the LaunchAgent plist (`src/common/utility_mac.mm:113`). In this plan it also derives the extension bundle ids and the App Group id (section 2.8) |
| `APPLICATION_SHORTNAME` | `ownCloud` | `ownCloudDev` | `Theme::appName()` (`theme.cpp:48-50`): the QApplication name (`src/gui/main.cpp:371`), and through it the settings directory (`src/libsync/configfile.cpp:214`); the keychain service and key prefix (`src/libsync/creds/credentialmanager.cpp:26, 77`); the VFS `providerName` (`src/gui/folder.cpp:462`); and the branded icon root (`src/resources/iconresources.cpp:39`) |
| `APPLICATION_NAME` | `ownCloud` | `ownCloud Dev` | The name shown in the UI (`theme.cpp:43-45`) |
| `APPLICATION_EXECUTABLE` | `owncloud` | `owncloud-dev` | The binary and `.app` bundle name (`src/gui/CMakeLists.txt:145`) |

`branding/OEM.cmake`:

```cmake
# Local development identity. Not committed: /branding/ is in .gitignore.
include("${CMAKE_SOURCE_DIR}/OWNCLOUD.cmake")   # start from the stock values

set(APPLICATION_NAME       "ownCloud Dev")
set(APPLICATION_SHORTNAME  "ownCloudDev")
set(APPLICATION_EXECUTABLE "owncloud-dev")
set(APPLICATION_REV_DOMAIN "com.example.owncloud-dev")
# APPLICATION_ICON_NAME stays "owncloud" (inherited), so the stock icons are found.
```

`branding/theme` is a symlink to the stock theme:

```sh
mkdir -p branding && ln -s ../src/resources/theme branding/theme
```

The symlink is needed because a non-default theme directory changes how icons are packaged:

- The build generates the icon resource file from `${OEM_THEME_DIR}/theme`, with aliases under the new short name (`cmake/modules/OCBundleResources.cmake:34, 89`).
- The app looks icons up under `:/client/<SHORTNAME>/theme` (`src/resources/iconresources.cpp:39`, `src/resources/resources.cpp:64`).

[unverified: that the stock theme folder has every icon the generated theme requires. Check this on the first configure. If CMake stops with `Icon … not found`, copy the folder instead of linking it and add the missing file.]

Keep the auto-updater off. `WITH_AUTO_UPDATER` already defaults to `OFF` (`CMakeLists.txt:95`), so a dev build never offers to replace itself with an official release.

### 11.2 Signing with your own Apple Developer team

- **Identity:** an "Apple Development: <name> (<TEAMID>)" certificate from the paid account, created in Xcode under Settings → Accounts → Manage Certificates. Running on your own Mac does not need a Developer ID certificate or notarisation.
- **Team prefix:** pass `-DSOCKETAPI_TEAM_IDENTIFIER_PREFIX=<TEAMID>.`, including the trailing dot (`CMakeLists.txt:136-138`). This variable exists today and already sets the Finder Sync App Group and Mach name. In this plan it also gives the File Provider App Group: `<TEAMID>.com.example.owncloud-dev` (section 2.8).
- **Code-signing identity:** pass `-DOC_CODESIGN_IDENTITY="Apple Development: <name> (<TEAMID>)"` for the `mac_sign_dev` target, which Phase 0 adds.
- **Development team for both Xcode projects:** pass `DEVELOPMENT_TEAM=<TEAMID>` to both `xcodebuild` calls. The Finder Sync project hard-codes `DevelopmentTeam = 9B5WD74GWJ` (`project.pbxproj:192, 196`) [recon], so override it on the command line rather than editing the project.
- **Provisioning profiles, only if Phase 0 shows they are needed:** team-prefixed App Group ids on macOS need no registration on the developer site (section 2.8). If File Provider or the App Group needs a profile anyway:
  1. Register both bundle ids (`com.example.owncloud-dev` and `com.example.owncloud-dev.FileProviderExt`) in the developer account.
  2. Create macOS Development profiles for them.
  3. Embed each as `Contents/embedded.provisionprofile` in its bundle before signing.
- **Signing order:** inside-out, without `--deep` on the outer bundle: the `.appex` bundles first, then the loose plugins and frameworks, then the app.
- **Ad-hoc signing stays the default** (`OC_CODESIGN_IDENTITY` = `-`) for anyone without a team. This setup does not depend on whether ad-hoc signing works; Phase 0 still records the answer.

### 11.3 Configure, build, install

Get dependencies through the repo's existing Conan setup (`conanfile.py`, as in `.github/workflows/conan-build.yml`), then add the options above. `BUILD_FILE_PROVIDER` and `mac_sign_dev` do not exist yet; Phase 0 adds them. An illustrative configure:

```sh
cmake -S . -B build-dev -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DSOCKETAPI_TEAM_IDENTIFIER_PREFIX=<TEAMID>. \
  -DBUILD_FILE_PROVIDER=ON \
  -DOC_CODESIGN_IDENTITY="Apple Development: <name> (<TEAMID>)"
cmake --build build-dev
cmake --build build-dev --target mac_sign_dev
# copy the signed owncloud-dev.app with ditto (keeps the signature) into /Applications
```

Run it from `/Applications`:

- File Provider refuses an app that macOS has moved to a quarantined location (`providerTranslocated`, section 5).
- Autostart is only set up for apps under `/Applications/` (`src/gui/application.cpp:162`).

### 11.4 What stays separate from an installed ownCloud client

- **A different bundle id gives separate File Provider state:** separate File Provider domains and `~/Library/CloudStorage/…` folders, a separate Finder Sync extension registration and a separate LaunchAgent.
- **A different short name gives separate settings and keychain entries.** Accounts set up in the official client are not visible to the dev build, and vice versa. [unverified: the exact macOS settings path. Phase 0 records where the dev build writes its config.]
- **Both clients can run at the same time.** Do not point a classic sync folder of each at the same local directory.

### 11.5 Testing against the local oCIS server

- **Sign-in:** add the account through the normal wizard with the local server URL. Sign-in uses oCIS's built-in identity provider and the client's localhost redirect listener (`src/gui/creds/oauth.cpp:88-121`) [recon].
- **Self-signed certificate:** the app's existing approve-certificate flow handles it (`src/gui/accountmanager.cpp:184-187`) [recon]. The extension never connects to the server, so it needs no trust settings and no network entitlement (section 5).
- **Change detection:** remote changes come from the 30 s Space poll. A change made in the oCIS web UI should appear in Finder within one poll interval plus the scan.
- **Test data:** a personal space and at least one project space, so the per-account domain shows Spaces as top-level folders (2.5); a folder with several thousand entries, for the enumeration paging and GUI-thread load check in Phase 2 (risk 4); and file names with Unicode normalisation and case differences (risk 12).

### 11.6 Effect on the rest of the plan

- **Decision 3 (team id):** for this build it is the developer's own team. It stays open only for an upstream release.
- **Decision 9 (developer account):** answered for this developer: a paid account is available.
- **Phase 0:** runs with this identity and signing setup. Whether ad-hoc signed builds can register a domain is still recorded for other contributors, but it no longer blocks.
- **Phase 6:** release signing, notarisation and the `owncloud/craft` changes are out of scope until the work is proposed upstream. Mode switching, branding and docs stay in.

---

## 12. Sources

Apple (read in this session, through the documentation JSON endpoints):

- https://developer.apple.com/documentation/fileprovider/nsfileproviderreplicatedextension
- https://developer.apple.com/documentation/fileprovider/nsfileprovidermanager
- https://developer.apple.com/documentation/fileprovider/nsfileprovidermanager/domainremovalmode
- https://developer.apple.com/documentation/fileprovider/nsfileproviderdomain
- https://developer.apple.com/documentation/fileprovider/nsfileprovideritemprotocol
- https://developer.apple.com/documentation/fileprovider/nsfileprovidercontentpolicy
- https://developer.apple.com/documentation/fileprovider/nsfileprovidermodifyitemoptions
- https://developer.apple.com/documentation/fileprovider/nsfileprovidererror/code
- https://developer.apple.com/documentation/fileprovider/nsfileproviderservicesource
- https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.application-groups

Limits of that reading: the pages give availability per type, not per member, and several abstracts are empty. Anything finer is marked [unverified] above.

Nextcloud desktop (`nextcloud/desktop`, master, read through the GitHub API in this session; GPL-2.0-or-later for the client, LGPL-3.0-or-later for `NextcloudFileProviderKit`; used as a design reference only):

- https://github.com/nextcloud/desktop/tree/master/shell_integration/MacOSX (CMake, entitlements templates, Xcode project)
- https://github.com/nextcloud/desktop/tree/master/shell_integration/MacOSX/NextcloudFileProviderKit (extension implementation, `Package.swift`, `Documentation.docc/ChangeEnumeration.md`, XPC headers under `Sources/NextcloudFileProviderXPC/include`)
- https://github.com/nextcloud/desktop/tree/master/src/gui/macOS (app side: domain manager, XPC, settings)

What Nextcloud's design tells us: the extension does its own networking (NextcloudKit) with an app password pushed over XPC; it keeps its own metadata database (Realm, now being migrated to SQLite through GRDB: both are dependencies in `Package.swift`); it carries a persisted change-delivery buffer to make `enumerateChanges` resumable; it ships a File Provider UI extension and a separate login-item broker for Finder Sync XPC; its build passes `ARCHS`, version and `DEVELOPMENT_TEAM` to `xcodebuild` and documents a build race between `xcodebuild` runs that share `SYMROOT`. I did not survey its issue tracker; "lessons from its issues" is limited to what the repository's own documents and commit titles show (upload conflicts detected with `If-Match`, Unicode normalisation, quota reporting, "Remove Download" on folders).

oCIS:

- https://doc.owncloud.com/ocis/7.3/deployment/services/s-list/sse.html (the SSE service exists; event list and replay not confirmed)

Recon reports: [`vfs-core.md`](macos-file-provider-recon/vfs-core.md), [`sync-engine.md`](macos-file-provider-recon/sync-engine.md), [`macos-build.md`](macos-file-provider-recon/macos-build.md), [`network.md`](macos-file-provider-recon/network.md). Claims I re-read in the repository are marked [repo]; the rest are [recon].
