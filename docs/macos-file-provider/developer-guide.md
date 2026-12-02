# macOS File Provider virtual files: developer guide

This guide covers the macOS virtual files mode (`Vfs::MacFileProvider`, mode string
`macfileprovider`): how it is built, how its parts fit together, how to run a signed
development build next to an installed ownCloud client, and how it is tested.
What users see is in [user-guide.md](user-guide.md). The design and its rulings are in
[plans/macos-file-provider-vfs.md](../../plans/macos-file-provider-vfs.md) and
[plans/macos-file-provider-execution.md](../../plans/macos-file-provider-execution.md);
where they disagree, the execution plan wins.

The feature is experimental and off by default (`BUILD_FILE_PROVIDER=OFF`). This guide
describes the state of the branch after Wave 5.

## Contents

- [Architecture](#architecture)
- [Building](#building)
- [A development identity and signing](#a-development-identity-and-signing)
- [Installing and enabling the provider](#installing-and-enabling-the-provider)
- [Tests](#tests)
- [Live gates](#live-gates)
- [Logs](#logs)
- [Resetting](#resetting)
- [Troubleshooting](#troubleshooting)
- [Known limits](#known-limits)

## Architecture

```
 Finder / apps
      |  POSIX I/O in ~/Library/CloudStorage/<app>-<domain display name>/<Space>/...
      v
 fileproviderd (macOS)       owns the on-disk replica, its own item database, eviction
      |  NSFileProviderReplicatedExtension callbacks
      v
 FileProviderExt.appex       Swift, sandboxed; no network, no credentials, no database
      ^  one NSXPCConnection per domain (dialled by the app; file data crosses as NSFileHandle)
      v
 owncloud.app                Qt, unsandboxed; owns OAuth, the keychain and all server I/O
   VFS plugin "macfileprovider" (src/plugins/vfs/mac)
```

The extension is a thin forwarder. Every system callback goes over XPC to the running app,
where the `mac` VFS plugin answers it from its own item store or with WebDAV requests made
through the account's existing `Account`. Only the app refreshes OAuth tokens, so there is
never a second refresher. The cost is that **the provider works only while the app runs**
(see [user-guide.md](user-guide.md#while-the-app-is-not-running)).

There is **one File Provider domain per account**. Each synced Space is a top-level folder in
it. The domain identifier is the account UUID without braces; its display name is
`<user display name> – <server host>` with `/` and `:` replaced by `-`.

A File Provider Space is still a `Folder` for the GUI, settings and lifecycle, but its
`SyncEngine` never runs (`Vfs::usesSyncEngine()` is false, so `Folder::canSync()` is false).
Its `FolderDefinition::localPath` is a private stub directory,
`<config dir>/fileprovider/<account uuid>/<folder id>/`, which holds the idle journal. The
Finder-visible path is `Vfs::filesystemRoot()`, surfaced as `Folder::userVisiblePath()`.

### App side: `src/plugins/vfs/mac`

| Class | Files | Role |
|---|---|---|
| `VfsMac` | `vfs_mac.{h,cpp}` | The `Vfs` for one `Folder` (one Space). `startImpl()` attaches the Space to the account's `DomainController`; `stop()` detaches; `unregisterFolder()` removes it. Forwards `setHostState()` and reports `backendStateChanged()`. `setPinState`, `pinState` and `availability` resolve the Space-relative path through the store; failed evictions of "free up space" come back as `Vfs::evictionsFailed()`. Forwards `Vfs::preservedUserDataLocation()`; `resumeInterruptedRemovals()` finishes the removals a quit interrupted for an account without a File Provider folder. |
| `DomainController` | `domaincontroller.{h,cpp}` | One per account (registry keyed by account UUID). Owns the `ItemStore`, the `FileProviderHost` and one `SpaceService` per attached Space. Adds the domain on the first attach. Removing a Space never announces its items deleted while the system may hold a change below them: the last Space (or a fallback) removes the domain with `PreserveDirtyUserData` and records where the system kept unsynced items (`OCC::FileProviderPreservedData`); a Space removed while others stay drains first (`FileProviderHost::waitForChangesBelow()`). Removals are persisted until done. Its header documents the rules, pins and "deliver before delete". Implements `BackendService`: answers the synthetic root, the working set, sync anchors and change batches itself, and routes item calls to the owning Space by `ItemStore::spaceIdFor`. Handles the hello and version check, sign-out, pause, quit and the provider being switched off in System Settings. |
| `SpaceBackend` | `spacebackend.{h,cpp}` | The `SpaceService` of one Space: listings, `fetchContents`, create, modify, delete, the conflict handling of plan §4.7, and the scan trigger. Its header documents every write rule. `performAction` pins ("Always Keep Downloaded", then asks the system to download) and unpins. Name collisions are resolved on the new item under a conflict name; `FilenameCollision` is never replied. |
| `ItemStore` | `itemstore.{h,cpp}` | One SQLite file per account, `<config dir>/fileprovider/<account uuid>/items.db`. Id-keyed rows with a change sequence and tombstones; sync anchors are `store_uuid` plus sequence. Main thread only. Schema version 2: the `uploads` table keeps interrupted resumable uploads (version 1 stores migrate in place). |
| `RemoteChangeScanner` | `remotechangescanner.{h,cpp}` | The etag-pruned PROPFIND walk. Walks only directories the system has listed and whose etag changed; commits upserts then tombstones in one transaction; signals the working set. One forced full pass every 6 hours per Space (etags ignored, listed directories only) catches changes whose etag did not propagate. |
| `TransferManager` | `transfermanager.{h,cpp}` | GET and PUT on descriptors handed over by the extension; at most 4 transfers at once, watchdog, cancel. Uploads send `X-OC-Mtime`, `OC-Checksum`, and `If-Match` or `If-None-Match: *` as the write requires. A new file larger than one chunk goes by `TusUploadJob` when the server offers TUS with creation-with-upload; an interrupted one keeps a row in the store and resumes (HEAD, PATCH) when the system sends it again. Edits (`If-Match`) stay on PUT. |
| `RemoteListingJob` | `remotelisting.{h,cpp}` | A `PropfindJob` parsed into `RemoteItem`s, including the directory's own entry (its `oc:id` and etag). |
| `ConflictPolicy` | `conflictpolicy.{h,cpp}` | Conflict file names (`Utility::makeConflictFileName`), excluded names, and the pure decision functions of plan §4.7. |
| item conversion | `itemconversion.{h,cpp}` | The single conversion from a stored row to the wire `Item`: versions, capabilities from `oc:permissions`, content policy. |
| `FileProviderHost` | `fileproviderhost.h`, `fileproviderhost_mac.{h,mm}`, `fileproviderhost_loopback.{h,cpp}`, `fileproviderhost_factory.cpp` | The platform seam: add and remove the domain, root path, dial the extension, signal enumerators, evict, request download, disconnect and reconnect, `signalErrorResolved`, `domainUserEnabled`, `openProviderSettings`. `MacFileProviderHost` uses `NSFileProviderManager`; the loopback host is a plain directory that records calls. |
| XPC adapter | `xpcbackendadapter_mac.{h,mm}` | The Objective-C object exported on the connection. Converts arguments, hops to the main thread, calls `BackendService`, converts replies and errors. The only place that changes threads. |

Everything behind the XPC adapter runs on the Qt main thread.

### GUI side: `src/gui`

| Class | Role for File Provider folders |
|---|---|
| `Folder` | Never syncs. Pushes `Vfs::setHostState()` from the account state and the pause; maps `Vfs::backendStateChanged()` to its sync state and keeps it as `Folder::backendState()`. |
| `FolderMan` | Creates and removes the folders, the account-level mode switch, and at startup `Vfs::resumeInterruptedRemovals()` for each account without a File Provider folder, loaded or kept (a kept definition's Space is still in the domain). Forwards `Vfs::evictionsFailed()` (`FolderMan::evictionsFailed`) and the changes of the preserved-data list (`FolderMan::preservedUserDataChanged`, from `FileProviderPreservedData::notifier()`: a domain removal often ends after the folders that asked for it are gone). |
| `AccountFoldersController`, `AccountFoldersView` (`FoldersGui/`) | The account's folder list: the "Use virtual files" / "Stop using virtual files" switch, the System Settings notice and action while the provider is switched off, "Always keep downloaded" and "Free up space" with the availability on a Space's row (`Vfs::setPinState("")`, `Vfs::availability("")`; the availability walks the Space's items, about 65 ms for 50,000 items in a debug build, so it is cached for 10 s and dropped on the folder's state changes and the pin actions), and a notice per preserved-data location (this account's and removed accounts') with "Show in Finder" and "Dismiss". Exported from `owncloudGui` for `AccountFoldersControllerTest`. |

### Extension side: `shell_integration/MacOSX/OwnCloudFileProvider`

An Xcode project with file-system-synchronised groups, built by CMake through `xcodebuild`
(target `mac_fileprovider`, its own `SYMROOT`) and copied to
`Contents/PlugIns/FileProviderExt.appex`.

| File | Role |
|---|---|
| `FileProviderExt/Extension.swift` | `NSFileProviderReplicatedExtension`: forwards item, fetch, create, modify, delete. |
| `FileProviderExt/Enumerator.swift` | Stateless enumerators; pages and anchors are opaque `Data` from the app. |
| `FileProviderExt/Item.swift` | `NSFileProviderItem` built from the app's item dictionary. |
| `FileProviderExt/BackendConnection.swift` | Holds the connection; the hello; with no connection rings the "bell" and waits up to 10 s, then fails with `serverUnreachable`. |
| `FileProviderExt/ServiceSource.swift` | `NSFileProviderServiceSource` (`isRestricted = true`); accepts the app's connection after the code-signing check. |
| `FileProviderExt/Transfers.swift` | Temp files, file handles and `Progress` per transfer; packages, symbolic links and other non-regular content fail locally with `excludedFromSync`. |
| `FileProviderExt/ErrorMapping.swift` | `OCFPErrorDomain` codes to `NSFileProviderError`. |
| `FileProviderExt/CustomActions.swift`, `MaterializedItems.swift` | "Always Keep Downloaded" / "Don't Keep Downloaded" actions, pinned badge, materialised-set reporting in batches of 500. |
| `Shared/*.h` | The wire contract, shared with the plugin's `.mm` files. |

### Contracts

The binding names live in headers; read them before changing either side.

| Header | What it fixes |
|---|---|
| `shell_integration/MacOSX/OwnCloudFileProvider/Shared/OCFileProviderKeys.h` | Protocol version, `OCFPErrorDomain` and its codes, item dictionary keys, capability and content-policy values, the service and bell names. |
| `shell_integration/MacOSX/OwnCloudFileProvider/Shared/OCFileProviderProtocol.h` | `OCFPBackendProtocol` (app exports, extension calls) and `OCFPExtensionProtocol` (extension exports). |
| `shell_integration/MacOSX/OwnCloudFileProvider/Shared/OCFileProviderInterfaces.h` | The `NSXPCInterface` class whitelists, used by both sides. |
| `src/plugins/vfs/mac/fptypes.h` | C++ `Item`, `ErrorCode`, `Error`, field and option bits, page tokens, `accountDataDir()`. |
| `src/plugins/vfs/mac/backendservice.h` | One pure virtual per protocol method; completions are invoked exactly once on the main thread. |
| `src/plugins/vfs/mac/spaceservice.h` | The per-Space service and the routing rules. |
| `src/plugins/vfs/mac/fileproviderhost.h` | The platform seam. |
| `src/plugins/vfs/mac/itemstore.h` | Schema and store API. |

Errors cross the wire as `NSError(OCFPErrorDomain, code, userInfo)`; the extension converts
them to `NSFileProviderError`, because some of them must carry an `NSFileProviderItem`.

Changing the wire protocol means bumping `OCFP_PROTOCOL_VERSION`: after an update an old
extension process may still be running, and the hello decides which side gives way.

### Data flow in short

- **Folder start:** `Folder::startVfs` → `VfsMac::startImpl` → `DomainController::attachSpace` →
  host `addDomain`, `domainRootPath`, `connectBackend` → the Space's `start()` runs in the
  background (a depth-0 PROPFIND of the Space root). Attaching does not wait for the network.
- **Browsing:** the system enumerates the root (answered from memory), then a folder
  (`SpaceBackend` lists it with a depth-1 PROPFIND, stores the children and pages from the store).
- **Remote changes:** `SpacesManager` polls the Spaces every 30 s; a changed Space triggers
  `requestScan()`. Unchanged root etag ends the scan after one PROPFIND. Changes are committed
  to the store and the working set is signalled; the system then asks for the change batch.
- **Writes:** create, modify and delete arrive from the extension with a file handle where there
  is content. The app replies only after the server confirmed the change and the item was
  listed again.
- **Quit:** `aboutToQuit` cancels transfers and disconnects the domain temporarily with
  "`<app name>` is not running".

## Building

Requirements: macOS 14.4 or newer, Xcode with the apple-clang the Conan profile names, and the
Conan dependencies as set up in the macOS job of
[.github/workflows/conan-build.yml](../../.github/workflows/conan-build.yml).

The option is Apple-only and off by default:

| CMake variable | Default | Meaning |
|---|---|---|
| `BUILD_FILE_PROVIDER` | `OFF` | Builds the `mac` VFS plugin and the extension, and appends `mac` to the VFS plugin list. |
| `OC_CODESIGN_IDENTITY` | `-` | Identity used by the `mac_sign_dev` target; `-` is ad hoc. |
| `OC_DEVELOPMENT_TEAM` | empty | Apple team id. Empty: `SOCKETAPI_TEAM_IDENTIFIER_PREFIX` without its trailing dot. |
| `SOCKETAPI_TEAM_IDENTIFIER_PREFIX` | empty | Existing variable: `<TEAMID>.` including the dot. Prefixes the App Group of both extensions. |
| `BUILD_TESTING` | as usual | Also builds the plugin tests and `owncloud-fpprobe` for the live gates. |

Derived values:

- App Group: `${SOCKETAPI_TEAM_IDENTIFIER_PREFIX}${APPLICATION_REV_DOMAIN}`.
- Extension bundle id: `${APPLICATION_REV_DOMAIN}.FileProviderExt`.
- Peer team (each side requires the other's signature to carry it): empty when the identity is
  ad hoc, else the effective development team. With an empty peer team the code-signing check
  is skipped with a warning.

A configure that sets a real identity without a team prints a warning.

Configure and build (the paths in angle brackets are yours):

```sh
source <generators>/conanbuild.sh
cmake -S . -B build-dev -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=<generators>/conan_toolchain.cmake \
  -DCMAKE_BUILD_TYPE=Debug \
  -DBUILD_TESTING=ON \
  -DBUILD_FILE_PROVIDER=ON \
  -DSOCKETAPI_TEAM_IDENTIFIER_PREFIX=<TEAMID>. \
  -DOC_CODESIGN_IDENTITY="Apple Development: <name> (<ID>)"
cmake --build build-dev
cmake --build build-dev --target mac_sign_dev
```

Without a certificate, leave out the last two `-D` options: everything builds and the unit
tests run with ad hoc signatures. Whether an ad hoc signed build can register a domain has not
been tested; the live gates were run with an Apple Development identity.

The plugin's sources and tests are explicit lists in `src/plugins/vfs/mac/CMakeLists.txt` and
`src/plugins/vfs/mac/test/CMakeLists.txt` (no globbing): a new file must be added there, and a
listed file that is missing fails the configure.

**Never run the File Provider from a build with the stock identity** (`com.owncloud.desktopclient`).
It would share domains, settings and keychain entries with an installed ownCloud client. The
app does not register its extension when it runs with the stock id from outside
`/Applications` or `~/Applications`, and `install_dev.sh` refuses the stock id, but the safe
rule is: unit tests in any build, live use only from a build with its own identity.

## A development identity and signing

### Branding

[admin/osx/setup_dev_branding.sh](../../admin/osx/setup_dev_branding.sh) writes the gitignored
`branding/OEM.cmake` and `branding/theme`:

```sh
admin/osx/setup_dev_branding.sh com.example.owncloud
```

| Variable | Value |
|---|---|
| `APPLICATION_NAME` | `ownCloud Dev` |
| `APPLICATION_SHORTNAME` | `ownCloudDev` (settings directory and keychain entries) |
| `APPLICATION_EXECUTABLE` | `owncloud-dev` (the bundle is `owncloud-dev.app`) |
| `APPLICATION_REV_DOMAIN` | the argument (bundle id; extension id and App Group derive from it) |
| `WITHOUT_AUTO_UPDATER` | `ON` |

Use a reverse domain you control. The script refuses the stock id and only replaces files it
wrote itself. `THEME.cmake` caches the theme directory, so **configure a new build directory**
after running it. Never commit `branding/`.

### Signing

The `mac_sign_dev` target (not part of `ALL`, defined in
[cmake/modules/OCMacDevSign.cmake](../../cmake/modules/OCMacDevSign.cmake)) runs
[admin/osx/sign_dev.sh](../../admin/osx/sign_dev.sh) with `OC_CODESIGN_IDENTITY`. It signs
inside out, without `--deep` and without the hardened runtime: each extension with its own
entitlements, the loose plugins, the probe (with the app's identifier and entitlements), then
the app with [admin/osx/owncloud.entitlements.in](../../admin/osx/owncloud.entitlements.in).

- Every build relinks the app and re-copies the extensions, which drops the signatures:
  **build `mac_sign_dev` again after every build.**
- The team the build was configured with must be the team the certificate signs with: its
  organisational unit, which is not always the id in parentheses in the certificate's name.
  `sign_dev.sh` checks this after signing and says which variable to change.
- An extension built for ad hoc signing (no peer team) is refused with a real identity, and the
  other way round: reconfigure with the identity you sign with.
- Release signing and notarisation are not done here.

To sign by hand, find your identity with `security find-identity -v -p codesigning`. An Apple
Development certificate of a paid team is what the live gates used.

## Installing and enabling the provider

### Install

```sh
admin/osx/install_dev.sh build-dev/bin/owncloud-dev.app            # to /Applications
admin/osx/install_dev.sh --register build-dev/bin/owncloud-dev.app # also lsregister + pluginkit -a
```

[admin/osx/install_dev.sh](../../admin/osx/install_dev.sh) copies the signed bundle with `ditto`
(which keeps the signature), refuses the stock bundle id and an unsigned bundle, and does not
start the app. Run the app from `/Applications`: File Provider refuses an app that macOS has
translocated, and autostart is only set up for apps there.

A copy made with `ditto` is unknown to `fileproviderd` until its extension is registered
(`addDomain` fails with FP -2001, underlying -2014). The app registers it itself before its
first `addDomain` (`pluginkit -a`; on that error, and only for a copy in `/Applications` or
`~/Applications`, `lsregister -f -R` plus `pluginkit -a` once more). `--register` does the same
by hand.

### Switch the provider on

On recent macOS versions (observed on macOS 27) third-party File Providers start switched off;
the client supports macOS 14.4 and newer, where this and the settings path may differ. Until
the user switches it on, adding
the domain and the XPC connection succeed, but every system access fails ("Sync is not
enabled", FP -2011) and `ls` or `cat` in the domain time out.

Switch it on once in **System Settings → General → Login Items & Extensions → File Providers**
(the path on macOS 27).
The entry appears only while a domain of the app exists, and the setting persists. The app
notices the change (`NSFileProviderDomain.userEnabled`, `domainUserEnabled` in the host), shows
"Switched off in System Settings" on the account's folders and offers an "Open System Settings"
button (`[FIFinderSyncController showExtensionManagementInterface]`), which opens System
Settings; whether it lands on the File Providers pane has not been verified.

The first access to `~/Library/CloudStorage` from a Terminal may show a privacy (TCC) dialog.

### Use it

Start the installed app, add an account and choose "Sync and download files as you use them".
The Spaces appear under Locations in Finder. See [user-guide.md](user-guide.md).

## Tests

All tests below run with `ctest` in a `BUILD_TESTING` build; none of them needs a signed build,
a domain or the network. The plugin tests use the in-memory fake server (`FakeAM`) and the
loopback host.

```sh
source <generators>/conanbuild.sh && source <generators>/conanrun.sh
ctest --test-dir build-dev --output-on-failure -R "SpaceBackend|DomainController"
```

### Test suites

| ctest name | Source | Registered | Covers |
|---|---|---|---|
| `VfsMacTest` | `src/plugins/vfs/mac/test/testvfsmac.cpp` | `BUILD_FILE_PROVIDER` | Plugin loading, mode string, start and error, host state forwarding. |
| `ItemConversionTest` | `.../test/testitemconversion.cpp` | `BUILD_FILE_PROVIDER` | Versions, capabilities, content policy. |
| `ItemStoreTest` | `.../test/testitemstore.cpp` | `BUILD_FILE_PROVIDER` | Sequences, change batches, tombstones, paging, recovery of a damaged store. |
| `RemoteListingTest` | `.../test/testremotelisting.cpp` | `BUILD_FILE_PROVIDER` | PROPFIND parsing. |
| `TransferManagerTest` | `.../test/testtransfermanager.cpp` | `BUILD_FILE_PROVIDER` | Downloads, uploads, headers, status mapping, cancel, timeouts, descriptors. |
| `ConflictPolicyTest` | `.../test/testconflictpolicy.cpp` | `BUILD_FILE_PROVIDER` | Conflict names, excluded names, decision table. |
| `RemoteChangeScannerTest` | `.../test/testremotechangescanner.cpp` | `BUILD_FILE_PROVIDER` | The scan, including a model-based convergence test. |
| `SpaceBackendTest` | `.../test/testspacebackend.cpp` | `BUILD_FILE_PROVIDER` | Read and write path, conflicts, deletes, including a model-based write test. |
| `DomainControllerTest` | `.../test/testdomaincontroller.cpp` | `BUILD_FILE_PROVIDER` | Routing, lifecycle, sign-out, pause, quit, including model-based lifecycle tests. |
| `XpcAdapterTest` | `.../test/testxpcadapter.mm` | `BUILD_FILE_PROVIDER` | Every protocol method over an in-process anonymous XPC listener; the host's seams. |
| `FpIntegrationTest` | `.../test/testfpintegration.cpp` | `BUILD_FILE_PROVIDER` | FolderMan, plugin, loopback host and fake server end to end. |
| `FolderManFileProviderTest` | `test/testfoldermanfileprovider.cpp` | `BUILD_FILE_PROVIDER` | A File Provider folder is never scheduled, watched or registered with the socket API; stub and settings handling; status mapping. |
| `FileProviderOptInTest` | `test/testfileprovideroptin.cpp` | always | The new-account wizard's virtual-files option. |
| `FileProviderModeSwitchTest` | `test/testfileprovidermodeswitch.cpp` | always (skips its File Provider cases without the plugin) | Switching an account both ways, including randomised scenarios. |
| `AccountFoldersControllerTest` | `test/testaccountfolderscontroller.cpp` | always (skips its File Provider cases without the plugin; offscreen) | The account's folder list: the switch offer, the System Settings notice and action, the pin actions with their refusals and eviction failures (at once, later, and after the system was given the pin change, through the plugin's classes and the loopback host's `setEvictionResult()`), the preserved-data notices, the startup resume of interrupted removals. |
| `TusUploadJobTest` | `test/testtusuploadjob.cpp` | always | The TUS upload job extracted into libsync. |
| `StaticBackendTest` | `test/fileprovider/teststaticbackend.cpp` | `BUILD_FILE_PROVIDER` | The probe's static backend. |
| `FakeServerProbeTest` | `test/fileprovider/testfakeserverprobe.cpp` | `BUILD_FILE_PROVIDER` | The probe's `--fake-server` mode on the loopback host. |
| `LiveGateL1LogicTest`, `LiveGateL2LogicTest` | `test/fileprovider/test_live_gate_l{1,2}_logic.sh` | `BUILD_FILE_PROVIDER` (macOS only) | The gate scripts' logic against a fake probe: their functions and step blocks, cut out of the scripts and loaded after `live_gate_lib.sh`. |

`FolderManFileProviderTest`, `FileProviderOptInTest`, `FileProviderModeSwitchTest` and
`AccountFoldersControllerTest` run with the plugin loaded; the other plugin tests link the plugin's object library directly.

The suite runs in a branded build too (`setup_dev_branding.sh`, or `-DOEM_THEME_DIR=<dir>` for
a branding directory elsewhere): `AppConfigTest` takes the expected names from the branding.

### Extension tests (XCTest)

```sh
xcodebuild test \
  -project shell_integration/MacOSX/OwnCloudFileProvider/OwnCloudFileProvider.xcodeproj \
  -scheme FileProviderExtTests -destination 'platform=macOS' \
  CODE_SIGN_IDENTITY=- SYMROOT=$PWD/build-dev/fp-xctest
```

The test target compiles the extension's sources itself; no host app and no signing identity
are needed.

### Packaging checks

[admin/osx/test_dev_packaging.sh](../../admin/osx/test_dev_packaging.sh) checks the signing,
install and branding scripts and the gates' guards against synthetic bundles (stage `scripts`,
the default, needs nothing built), the generated `Info.plist` and entitlements for several
team and identity settings (`configure`), and a real ad hoc signed bundle (`build`, with
`OC_TEST_BUILD_DIR`). It never launches an app, never runs `pluginkit` and never signs with
anything but the ad hoc identity. Its exit status is the number of failed checks.

### Continuous integration

The macOS jobs of [.github/workflows/conan-build.yml](../../.github/workflows/conan-build.yml)
build with `BUILD_FILE_PROVIDER=ON`; Craft's macOS job in `main.yml` keeps testing the default.

| Job | Configuration | Runs |
|---|---|---|
| `macos-armv8` | ad hoc settings (no team, no peer check) | `ctest`, the XCTests (`xcodebuild test` as above), `test_dev_packaging.sh scripts` |
| `macos-armv8-fp-team` | `SOCKETAPI_TEAM_IDENTIFIER_PREFIX=ABCDE12345.` and `OC_CODESIGN_IDENTITY="Apple Development: CI (ABCDE12345)"`: a made-up team, so the peer team is set | checks the built extension's `OCFPTeamIdentifier`, then `ctest` |
| `macos-x86_64` | ad hoc settings | `ctest` |

The team job builds the code-signing requirement into the host and the extension; the unit
tests get past it only through `MacFileProviderHostSeam::skipPeerRequirement`, so
`XpcAdapterTest` fails there if that seam breaks. Nothing is signed: `mac_sign_dev` is not part
of the build, and the extension is always built with `CODE_SIGN_IDENTITY=-`. To do the same
locally, configure a separate build directory with those two options.

### Environment variables

| Variable | Used by | Effect |
|---|---|---|
| `OWNCLOUD_FILEPROVIDER_TEST_ROOT=<dir>` | plugin | Selects the loopback host: each domain is a plain directory under `<dir>`, nothing talks to `NSFileProviderManager`. Honoured only by builds with `BUILD_TESTING` (the define `OC_FP_LOOPBACK_HOST`); the app logs a warning when it is set. A build without the tests always uses the real File Provider. Tests set it themselves. |
| `OWNCLOUD_DISABLE_FAVLINKS` | `Utility::setupFavLink` | Set by the test loader so that tests never add Finder sidebar entries. |
| `FP_MODEL_SEEDS=<n>` | `RemoteChangeScannerTest` (`testModelBasedConvergence`) | Runs seeds 1..n of every mode instead of the chosen default seeds. |
| `FP_MODEL_TRACE=1` | `RemoteChangeScannerTest`, `SpaceBackendTest` | Prints what each model run did. |
| `FP_WRITE_MODEL_SEEDS=<n>` | `SpaceBackendTest` (`testModelBasedWrites`) | Seeds 1..n (default 16), each with etags and with checksums. |
| `FP_WRITE_MODEL_ITERATIONS=<n>` | `SpaceBackendTest` | Steps per run (default 60). |
| `FP_WRITE_MODEL_STRICT=1` | `SpaceBackendTest` | Fails the documented known findings (the `testKnown...` tests) instead of counting them. |
| `FP_MODEL_TRACE_DIR=<dir>` | `SpaceBackendTest` | Writes the log of a failing run to `<dir>/seed-<n>-<mode>.log`. |
| `OCFP_MODEL_SEEDS=<n>`, `OCFP_MODEL_SEED_BASE=<n>` | `DomainControllerTest` (`testHostStateModelSequences`, default 200 seeds; `testInterruptedStartModelSequences`, default 30) | Number of seeds and the first seed. A failure prints the pair that reproduces it. |
| `OCFP_MODEL_STEPS=<n>` | `DomainControllerTest` | Steps per lifecycle sequence (default 60). |
| `OCFP_MODEL_TRACE=<n>` | `DomainControllerTest` | Lines of the trace tail printed on failure (default 14). |
| `OWNCLOUD_FPSWITCH_SEED=<n>` | `FileProviderModeSwitchTest` | Runs that randomised scenario alone, to reproduce a failure. |
| `OWNCLOUD_FPSWITCH_SEEDS=<n>` | `FileProviderModeSwitchTest` | Runs n more scenarios than the fixed ones. |
| `OWNCLOUD_FPSWITCH_VERBOSE`, `OWNCLOUD_FPSWITCH_LIVE` | `FileProviderModeSwitchTest` | Print each scenario's journal at the end, or as it happens. |
| `OWNCLOUD_FPSWITCH_LENIENT_REPORT` | `FileProviderModeSwitchTest` | Tolerates the old reporting of the final sync's conflict, for comparison. |
| `FP_STRESS_SEED=<n>` | XCTest `MaterializedItemsStressTests` | Repeats a stress run with that seed. `xcodebuild test` passes only variables prefixed with `TEST_RUNNER_` to the tests, with the prefix removed: set `TEST_RUNNER_FP_STRESS_SEED=<n>`. |

A failing model run prints its seed; rerun it alone with the seed variables above.

## Live gates

The live gates drive a real domain from an installed, branded, signed development build. They
use `owncloud-fpprobe`, a test executable that `BUILD_TESTING` places in the bundle's
`Contents/MacOS` and that `sign_dev.sh` signs with the app's identifier, so the system takes it
for the app. The probe uses the plugin's classes directly; it never starts the app, and the
scripts never run `pluginkit` or `lsregister` themselves. **The probe is never part of a release.**

| Gate | Script | What it checks |
|---|---|---|
| L0 | [test/fileprovider/live_gate_l0.sh](../../test/fileprovider/live_gate_l0.sh) | `owncloud-fpprobe --static`: domain add, dial, hello both ways, `ls`, `cat`, reconnect, the bell after the extension is killed, domain removal. 9 steps. |
| L1 | [test/fileprovider/live_gate_l1.sh](../../test/fileprovider/live_gate_l1.sh) | `--fake-server`: the real `DomainController` and `SpaceBackend` against a fake server with two Spaces: a 5,000-entry folder, remote changes, clashing names, writes reaching the server (step 8: create, mkdir, move, delete; L2 covers the write matrix), eviction, offline and online, quit and relaunch, self-registration. 14 steps. |
| L2 | [test/fileprovider/live_gate_l2.sh](../../test/fileprovider/live_gate_l2.sh) | `--fake-server`, writable: create, edit, rename, move, delete, conflicts, safe-save, collisions, excluded names, quota, rejected deletes, xattrs and tags, eviction, pin actions, sign-out, pause, provider switched off, timing, quit. 17 steps; some ask for a manual observation. |

The three scripts share [test/fileprovider/live_gate_lib.sh](../../test/fileprovider/live_gate_lib.sh)
(the guard, the report, the probe's control channel, the removal and the summary); it is
sourced from next to the gate, so keep the directory together.

Prerequisites: a build with `BUILD_FILE_PROVIDER=ON` and `BUILD_TESTING=ON`, signed by
`mac_sign_dev` after the last build, installed to `/Applications` with `install_dev.sh`, and the
provider switched on in System Settings (step 1 fails at once with instructions when it is off).

```sh
test/fileprovider/live_gate_l0.sh --dry-run /Applications/owncloud-dev.app   # arguments and guard only
test/fileprovider/live_gate_l0.sh /Applications/owncloud-dev.app
test/fileprovider/live_gate_l1.sh [--no-prompt] [--out <dir>] /Applications/owncloud-dev.app
test/fileprovider/live_gate_l2.sh [--no-prompt] [--apps] [--exists-check] [--out <dir>] /Applications/owncloud-dev.app
```

- Run them from a normal Terminal session (not a sandboxed one): they need
  `~/Library/CloudStorage`, `fileproviderd` and the unified log.
- Each refuses the stock bundle id, a bundle outside `/Applications`, a bundle without the probe
  or the extension, a signature that doesn't verify, and a probe that is already running.
- Each step reports PASS, FAIL or SKIP (L1 and L2 also INFO and OBSERVE) and has a timeout.
  The report, the File Provider log and the TCC log go to `--out` (default: a new directory in
  `$TMPDIR`).
- Exit status: 0 when everything passed and the domain is removed, 1 to 99 the number of
  failures, 100 for a usage or guard error. The domain is removed at the end whatever happens,
  also on Ctrl-C.
- `--no-prompt` records the manual observations as OBSERVE instead of asking; `--apps` (L2) also
  saves a document with TextEdit through `osascript`.
- `--exists-check` (L2) times a `QFileInfo::exists()` on a Space's folder from the probe's main thread,
  right after the Space is attached and before anything was listed, and reports it as the answer
  F1 (INFO, never a failure): whether a look at the domain from the app's GUI thread stalls on this
  macOS (findings F1 and F2 of the final review). Step 1 then waits up to 5 more minutes for it.
- A passing L0 takes a few minutes, L1 about 10 minutes, L2 about 15 minutes, plus prompts.

The probe can also be run by hand:

```sh
P=/Applications/owncloud-dev.app/Contents/MacOS/owncloud-fpprobe
$P --static                 # domain "fpprobe-static"; one event per line on stdout
$P --remove                 # remove it
$P --fake-server            # domain "fpprobe-fake"; commands on stdin (add, edit, scan, offline, ...)
$P --fake-server --event-times <file>   # also every event line, prefixed with its time (ms since the epoch)
$P --fake-server --exists-on-attach alpha   # look at Alpha's folder on the main thread once it is attached (EXISTS)
$P --fake-server --remove
```

L1 and L2 pass `--event-times` to a probe that has it; L2 times the system's retries of a refused
upload (step 6) with it. The probe's `list` reply carries each item's id, so names with blanks
can be compared by id too.

The fake server's store lives in `$TMPDIR/owncloud-fpprobe-fake` unless `--state-dir` says
otherwise. The probe's usage text lists all control commands; `test/fileprovider/probe/fakeserverprobe.h` documents them.

## Logs

- App side: the Qt logging categories `plugins.vfs.mac`, `plugins.vfs.mac.domain`,
  `plugins.vfs.mac.space`, `plugins.vfs.mac.scanner`, `plugins.vfs.mac.listing`,
  `plugins.vfs.mac.transfers`, `plugins.vfs.mac.itemstore`, `plugins.vfs.mac.host`,
  `plugins.vfs.mac.xpc`, `plugins.vfs.mac.loopback`, in the client's normal log.
- Extension: `os_log` with the extension's bundle id as subsystem, categories `extension`,
  `service`, `transfers`, and others. Names are logged as private.
- System: for example
  `log show --last 5m --predicate 'subsystem CONTAINS "fileprovider" OR process == "FileProviderExt"'`.

## Resetting

1. **Remove the domain through the app.** Removing the account, "Stop using virtual files", or
   removing every Space folder of the account removes the domain (with `preserveDirtyUserData`),
   deletes `items.db` and the stub directories. If macOS reports a location where it preserved
   unsynced edits, it is logged at warning level, added to
   `FileProvider/<account uuid>/preservedUserData` in the client's settings and shown on the
   account's page until dismissed. A removal the app was quit during is finished at the next
   start (`FileProvider/<account uuid>/removingSpaces` lists the Spaces still to remove).
2. **Probe domains:** `owncloud-fpprobe --remove` and `owncloud-fpprobe --fake-server --remove`;
   delete `$TMPDIR/owncloud-fpprobe-fake` to start the fake server from its seed.
3. **The item store:** `<config dir>/fileprovider/<account uuid>/` holds `items.db` and the stubs.
   `<config dir>` is `ConfigFile::configPath()`, Qt's `AppConfigLocation`; for the branded
   build that is `~/Library/Preferences/ownCloudDev/`. Deleting the directory while the app is
   quit is recovered on the next start: stubs are re-created, the store starts fresh with a new
   identity, the system's anchors are answered "expired" and it enumerates again.
4. **Orphaned domains** (a domain whose account is no longer in the configuration, for example
   after deleting the settings directory) are not cleaned up automatically, and the repository
   has no tool that removes an arbitrary domain of the app. Avoid creating them: remove accounts
   through the app before deleting settings.

## Troubleshooting

| Symptom | Cause and fix |
|---|---|
| `addDomain` fails with FP -2001 (underlying -2014) | The extension of this copy isn't registered. The app retries after `lsregister` and `pluginkit -a`; by hand: `install_dev.sh --register`. |
| Domain is added but every access fails with -2011 "Sync is not enabled", `ls` times out | The provider is switched off: System Settings → General → Login Items & Extensions → File Providers. |
| Setup error "macOS does not allow … while the app runs from a quarantined location" | The app was translocated. Move it to `/Applications` with `install_dev.sh`. |
| Setup error "File Provider backend not available in this build", log "No File Provider extension at …" | The bundle has no `Contents/PlugIns/FileProviderExt.appex`: build the whole project (target `mac_fileprovider` copies it) with `BUILD_FILE_PROVIDER=ON`. |
| Setup error "The File Provider extension of … was not found. Reinstall …" | The system can't find the provider (`NSFileProviderErrorProviderNotFound`): reinstall with `install_dev.sh --register`. |
| `sign_dev.sh` reports a team mismatch | Set `OC_DEVELOPMENT_TEAM` (or the prefix) to the certificate's organisational unit, reconfigure and build again. |
| `codesign --verify` fails after a build | Build `mac_sign_dev` again. |
| A new source or test file is not compiled | Add it to the explicit list in the plugin's CMake file and reconfigure. |

## Known limits

- The provider works only while the app runs. With the app quit, downloaded files stay
  readable and listed folders browsable; everything else fails until the app is back.
- All backend work runs on the GUI thread. Listing a 5,000-entry folder stalled the main thread
  for at most 279 ms in the live gates.
- **Name collisions** are resolved on the new item (ruling 6a): the system accepted the
  conflict-named reply and left the server's file alone in Live Gate L2 (fake server); not yet
  confirmed against oCIS, which ignores `If-None-Match: *` on PUT and TUS.
- **Unsynced edits on domain removal.** Whether `PreserveDirtyUserData` actually preserves
  anything, and where, has not been verified live. Removing one Space while others stay drains
  it for at most `DomainController::drainTimeout()` (2 minutes) and otherwise falls back to
  removing and setting up the whole domain again, which makes the staying Spaces enumerate afresh.
  The one 2-minute budget covers both the check of the Space's local folder (on a worker thread,
  never the GUI thread; a folder it can't read counts as holding local-only items) and the wait
  for the system to hand over the local changes; a check still running at the end falls back too.
- Preserved-data notices of a removed account are shown on every other account's page; with no
  account left they appear once one is added. Nothing removes the list's entries but "Dismiss"
  (also not removing an account).
- `resumeInterruptedRemovals()` needs the account: a removal interrupted by a quit while the
  account itself was being removed is not finished. An account with a File Provider definition
  that could not be loaded waits until it loads.
- A recursive delete of a folder nobody has opened lists it inside the delete, up to 200 folders
  and 5,000 entries; a bigger one is rejected.
- Only new files are resumable uploads; edits (`If-Match`) and small files start over. Downloads
  are not resumed: the extension hands a fresh temp file to every fetch.
- The client's "Always keep downloaded" and "Free up space" act on a Space's root only; Finder's
  actions act on any item.
- Names that clash by case or Unicode normalisation: the second one is withheld and logged, not
  shown in the client's GUI.
- Packages, symbolic links and other non-regular files are not uploaded.
- An account uses either virtual files or synchronized folders for all its Spaces, never both.
- Orphaned domains are not cleaned up automatically.
- Release signing, notarisation, the Craft pipeline and Sparkle updates with the extension are
  not done.
