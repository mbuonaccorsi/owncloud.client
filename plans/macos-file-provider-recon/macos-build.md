# macOS app extensions in the ownCloud client: build, packaging, signing and IPC today

The repo ships one extension, a small Objective-C Finder Sync `.appex`. It is built by a CMake custom target that runs `xcodebuild` on an old Xcode project, ad-hoc signed, and copied into the app bundle. The extension talks to the main app over **NSConnection / Distributed Objects**, a deprecated API. The main app has **no entitlements file and no signing or notarisation logic in this repo**: release signing happens in the external Craft setup. The 2021 FileProvider branch has almost nothing reusable.

## 1. Finder Sync Xcode project (`shell_integration/MacOSX`)

**Layout**
- `OwnCloud.xcworkspace` only references `OwnCloudFinderSync/OwnCloudFinderSync.xcodeproj` (`contents.xcworkspacedata:4-6`). CMake uses the project directly, not the workspace.
- The project file is old:
  - `objectVersion = 46` (`project.pbxproj:6`)
  - `compatibilityVersion = "Xcode 3.2"` (`:207`)
  - `LastUpgradeCheck = 0630` (`:189`)

**Targets**
- `desktopclient` (`:146-164`) is a fake host app, there only so the extension can be debugged in Xcode (`desktopclient/main.m:9-10`). Its bundle id is hardcoded to `com.owncloud.$(PRODUCT_NAME)` (`desktopclient/Info.plist:12`).
- `FinderSyncExt` (`:165-182`) is `com.apple.product-type.app-extension`.
- `DevelopmentTeam = 9B5WD74GWJ` (`:192,196`). The App Groups capability is enabled (`:197-201`).

**Language**
- Pure Objective-C with ARC (`CLANG_ENABLE_OBJC_ARC = YES`). There is no Swift and no bridging header.
- Sources: `FinderSync.m` (194 lines) and `SyncClientProxy.m` (156 lines).

**Build settings**
- `CODE_SIGN_IDENTITY = "-"`, i.e. ad-hoc (`:415,469`).
- `CODE_SIGN_ENTITLEMENTS = FinderSyncExt/FinderSyncExt.entitlements` (`:414,468`).
- `CODE_SIGN_INJECT_BASE_ENTITLEMENTS = NO` in Release (`:470`).
- `MACOSX_DEPLOYMENT_TARGET = 14.4` (`:437,486`).
- `SKIP_INSTALL = YES`.
- Default user settings: `OC_APPLICATION_REV_DOMAIN = com.owncloud.desktopclient`, `OC_SOCKETAPI_TEAM_IDENTIFIER_PREFIX = ""` (`:439-442,488-491`).
- No `ENABLE_HARDENED_RUNTIME` and no `ARCHS` are set.

**`FinderSyncExt/Info.plist`**
- `CFBundleIdentifier = $(OC_APPLICATION_REV_DOMAIN).$(PRODUCT_NAME)`, which gives `com.owncloud.desktopclient.FinderSyncExt` (`:14`).
- `NSExtensionPointIdentifier = com.apple.FinderSync` (`:36`).
- Custom key `SocketApiPrefix = $(OC_SOCKETAPI_TEAM_IDENTIFIER_PREFIX)$(OC_APPLICATION_REV_DOMAIN)` (`:5-6`).
- The version is hardcoded to `1.0` / `1` (`:21-26`).

**`FinderSyncExt.entitlements`**
- `com.apple.security.app-sandbox = true` (`:5-6`).
- `com.apple.security.application-groups = [$(prefix)$(OC_APPLICATION_REV_DOMAIN)]` (`:7-10`).
- With the default empty prefix the group is `com.owncloud.desktopclient`, which has neither a team prefix nor the `group.` prefix.

**How CMake drives it (`shell_integration/MacOSX/CMakeLists.txt`)**
- `add_custom_target(mac_overlayplugin ALL xcodebuild -project … -target FinderSyncExt -configuration Debug|Release SYMROOT=…)` (`:15-24`).
- It passes these as xcodebuild settings: `OC_OEM_SHARE_ICNS`, `OC_APPLICATION_NAME`, `OC_APPLICATION_REV_DOMAIN`, `OC_SOCKETAPI_TEAM_IDENTIFIER_PREFIX`, and `MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}`.
- It depends on `owncloud` for the `.icns` (`:25`). A shell-script build phase copies the icon in (`project.pbxproj:260`).
- A POST_BUILD `copy_directory` puts `FinderSyncExt.appex` into `$<TARGET_FILE_DIR:owncloud>/../PlugIns/` (`:26-27`).
- Included when `BUILD_SHELL_INTEGRATION` is ON, which is the default (`CMakeLists.txt:92,183-184`; `shell_integration/CMakeLists.txt`).

**Xcode 27 change** (`changelog/unreleased/12705.md`, commit `99f1ad9fc`)
- The project said 10.15, and Xcode 27 accepts only 12.0 and newer.
- The fix passes `CMAKE_OSX_DEPLOYMENT_TARGET` to xcodebuild and bumps the project itself.
- `39e53e842` (Qt 6.12.1, `12724.md`) then moved both to 14.4.

## 2. How the Finder extension talks to the main app

**The mechanism is NSConnection / Distributed Objects over a named Mach port.** It is not XPC and not a socket on macOS.

**Server side (main app)**
- `SocketApiServerPrivate` creates an `NSConnection`, calls `setRootObject:server` (`src/gui/socketapi/socketapisocket_mac.mm:260-266`), then `registerName:` (`:247-252`).
- `writeData` makes a blocking DO call. There is a FIXME about the missing `oneway` (`:174-177`).
- A `QIODevice` shim makes it look like a `QLocalSocket` to `SocketApi` (`socketapisocket_mac.h:24-67`). It is compiled only on APPLE (`src/gui/socketapi/CMakeLists.txt:5-7`).
- The file uses manual `retain`/`release`, so it is built without ARC.

**Service name**
- `Utility::socketApiSocketPath()` returns `SOCKETAPI_TEAM_IDENTIFIER_PREFIX + orgDomainName() + ".socketApi"` (`src/gui/guiutility_mac.mm:53-59`).
- The prefix is a compile definition (`src/gui/CMakeLists.txt:120`) taken from a CMake cache variable that defaults to `""` (`CMakeLists.txt:136-138`).
- **No file in the repo sets it**, so it must come from the external Craft blueprint.
- The comment's example official prefix is `9B5WD74GWJ.`, but `.craft.ini:59` signs as `ownCloud GmbH (4AP2STM4H5)`. These are two different team IDs, and someone needs to confirm which one is live.

**Client side (extension)**
- `FinderSync.m:26-60` reads `SocketApiPrefix` from its own Info.plist and appends `.socketApi`.
- `SyncClientProxy.m:46` calls `[NSConnection connectionWithRegisteredName:host:nil]`, retries every 5 s (`:76-79`), and exchanges line-based `VERB:path\n` messages (`:92-148`).
- A sandboxed extension may look up Mach names prefixed with its App Group id, which is why the prefix must match.

**Starting the extension**
- `Utility::startShellIntegration()` runs `pluginkit -a …/Contents/PlugIns/FinderSyncExt.appex/` and `pluginkit -e use -i <revdomain>.FinderSyncExt` (`guiutility_mac.mm:27-51`).
- `SocketApi::startShellIntegration()` calls `listen()` and then that function (`socketapi.cpp:168-179`).
- `socketapi.cpp:136-139` has a comment saying the main app "belong[s] to an App Group". **That is not true:** the main app has no entitlements.

**Other macOS files**
- `src/libsync/platform_mac.mm`: NSApplication delegate.
- `src/common/utility_mac.mm`: LaunchAgents plist in `~/Library/LaunchAgents` (`:113,186`). The main app writes outside any container, so it is clearly unsandboxed.
- Also: `settingsdialog_mac.mm`, `folderwatcher_mac.cpp` (FSEvents), `updater/sparkleupdater_mac.mm`.

**`origin/work/macos-use-local-socket`** (Erik Verbruggen, 2021-11, 2 commits: `16acce08b`, `3535be9cf`; 19 files, +630/−740)
- Deletes `socketapisocket_mac.*` and `SyncClientProxy.*` and uses the plain `QLocalServer` path on macOS too.
- The socket is `containerURLForSecurityApplicationGroupIdentifier(prefix + "." + revdomain)/GUI.socket`.
- Adds Swift files to the extension: `LocalSocketClient.swift` (AF_UNIX and DispatchSource), `LineProcessorV1.swift`, and a bridging header.
- Changes the prefix convention to "no trailing dot" in CMake, the Info.plist and the entitlements.
- It is the only precedent for Swift in that Xcode project. It is about 3,400 commits stale.

## 3. App bundle construction

**Bundle**
- `CMAKE_OSX_DEPLOYMENT_TARGET "14.4"` is FORCE-cached before `project()` (`CMakeLists.txt:8`).
- `MACOSX_BUNDLE` itself is not set explicitly. It almost certainly comes from ECM `KDECMakeSettings` (`CMakeLists.txt:38`), but I could not check the ECM source on this machine.
- `MACOSX_BUNDLE_INFO_PLIST` is `src/gui/MacOSXBundleInfo.plist` (`src/gui/CMakeLists.txt:196`). Resources go to `Resources` (`:186-194`).

**`MacOSXBundleInfo.plist`**
- `CFBundleIdentifier = ${APPLICATION_REV_DOMAIN}` (`:13-14`).
- Versions come from `MIRALL_VERSION_*`.
- `LSMinimumSystemVersion = ${CMAKE_OSX_DEPLOYMENT_TARGET}` (`:37-38`).
- Sparkle keys (`:29-36`).

**Branding**
- `OWNCLOUD.cmake:1-13`: `APPLICATION_NAME/SHORTNAME/EXECUTABLE/VENDOR`, and `APPLICATION_REV_DOMAIN = com.owncloud.desktopclient`.
- `THEME.cmake:23-43`: an OEM `OEM.cmake` overrides these. `APPLICATION_REV_DOMAIN_INSTALLER` is `com.ownCloud.client` for the stock build.
- `Theme::orgDomainName()` returns `APPLICATION_REV_DOMAIN` (`src/libsync/theme.cpp:55`).
- Every new extension id, App Group id and Mach or XPC service name has to be derived from these, so branded builds get distinct ones.

**VFS plugins**
- `add_vfs_plugin()` builds a `MODULE` called `ownCloud_vfs_<name>`. On APPLE it sets `LIBRARY_OUTPUT_DIRECTORY` to `owncloud.app/Contents/PlugIns/` and symlinks it next to the test binaries (`cmake/modules/OCAddVfsPlugin.cmake:9-25`). There is no install rule on APPLE.
- They are loaded by name through `QPluginLoader(pluginFileName("vfs", name))` (`src/common/plugin.cpp:25-28`, `src/common/vfs.cpp:~191,~244`).
- `VIRTUAL_FILE_SYSTEM_PLUGINS` defaults to `off win` (`CMakeLists.txt:134`). There is no macOS plugin today.
- `Contents/PlugIns/` therefore already holds both loose VFS dylibs and the `.appex`.

**Packaging and signing**
- `admin/osx/`: a Packages.app `.pkg` (`create_mac.sh.cmake:33-38`), `productsign` only for the installer (`:48-57`), and a `post_install.sh.cmake:11-19` that re-registers the Finder extension with `pluginkit`.
- `.craft.ini:101` has `MacPkgPackager` commented out, so Craft's default packager is probably used and these scripts may be legacy.
- **There is no `codesign`, notarytool, hardened-runtime setting or entitlements for the main app anywhere in the repo.**
- `.craft.ini:55-60` only enables Craft's `CodeSigning` (`MacDeveloperId = ownCloud GmbH (4AP2STM4H5)`, a keychain path, and `SIGN_PACKAGE` from the environment). Re-signing the `.appex` with its entitlements, and notarisation, happen inside the external Craft blueprint (`owncloud/craft`).
- `conanfile.py` and `PACKAGING.md` have nothing on macOS signing. PACKAGING.md is Linux-only, and the Conan path has no packaging step yet.

## 4. macOS CI

- **`main.yml` (Craft):** `macos-clang-arm64` on `macos-15` (`:38-42`). It builds, runs the tests with `craft --test` (`:146-148`) and packages (`:150-156`). There is no signing on PRs (`SIGN_PACKAGE = False`).
- **`conan-build.yml`:**
  - `macos` job on `macos-26`, which picks the Xcode whose clang is apple-clang 21, i.e. Xcode 27.x (`:220-240`). It builds with `BUILD_TESTING=ON` and runs `ctest` (`:259-271`), and uploads crash reports on failure.
  - `macos-x86_64` job on `macos-26`, cross-built and run under Rosetta (`:387-471`).
- Both builds include `mac_overlayplugin`, so the `.appex` is built with ad-hoc signing. `ARCHS` is not passed to xcodebuild, so the extension's architecture is not tied to `CMAKE_OSX_ARCHITECTURES`.
- **The GUI tests (`gui-tests.yml`) run on Linux only.** No job exercises the extension at runtime.

## 5. Credentials and keychain

- `CredentialManager` (`src/libsync/creds/credentialmanager.cpp:72-123`) uses `QKeychain::Write/Read/DeletePasswordJob(Theme::appName())`, one item per key.
- Key format: `"<appName>_credentials:<host>:<accountUuid>:<key>"` (`:24-57`). Values are CBOR.
- The index of known keys is kept in QSettings under `Credentials/<scope>` (`:167-171`).
- The OAuth refresh token is stored under `http/oauthtoken` (`src/gui/creds/credentials.cpp:46,144,383`). Fetching happens in `fetchCredentialsFromKeychain()` (`:142-160`).
- qtkeychain 0.15.0 comes from Conan (`conanfile.py:85`).
- The repo never sets a keychain access group, `kSecAttrAccessGroup` or the data-protection keychain.
- From memory, not checked here: qtkeychain's Apple backend writes plain generic-password items to the login keychain, with an ACL bound to the creating app's code signature, and has no access-group API.
- **So a separate sandboxed extension cannot share these items today.** It would get a keychain prompt or be denied.
- Options to evaluate:
  - (a) The extension never touches credentials and asks the main app for tokens or requests over IPC.
  - (b) Switch to the data-protection keychain with a shared `keychain-access-groups` entitlement. That entitlement needs a Developer ID provisioning profile embedded in both the app and the `.appex`, and it means changing or bypassing qtkeychain.
- Config lives in `QStandardPaths::AppConfigLocation` (`src/libsync/configfile.cpp:209-214`). That is outside any sandbox container, so the extension cannot read the account config or the sync journals either.

## 6. `origin/work/register-folder-with-FileProvider` (Erik Verbruggen, 2021-11/12)

- Four commits (`53a8d0a9a`, `281c5c926`, `c000b5e0f`, `cd449986d`); 11 files, +201/−154. None of it touches the shell integration, Xcode or File Provider APIs. It only prepares the core:
  - renames `navigationPaneClsid` to a platform-neutral folder `uuid`
  - adds `QUuid uuid` to `VfsSetupParams`
  - renames `Vfs::stop()`/`unregisterFolder()` to `stopForExit()`/`stopAndUnregisterFolder()`
  - SonarCloud cleanups in `FolderMan`/`FolderDefinition`
- It forked about 3,460 commits ago (merge base `29e4978ab`, 2021-11-30) and touches the since-removed `suffix` plugin, so it **cannot be merged**.
- Reusable as ideas only:
  - Master already gives each `FolderDefinition` a UUID (`src/gui/folder.cpp:1119`), which could become the `NSFileProviderDomain` identifier. Passing it through `VfsSetupParams` (currently `vfs.h:44-80`) is still worth doing.
  - Splitting "stop for exit" from "unregister the domain" maps directly onto keeping the domain versus calling `NSFileProviderManager.remove(domain)`.

## What a File Provider extension would need

**Build**
- A new Xcode target (`com.apple.product-type.app-extension`), either in the existing project or in a new, modern-format project. Swift needs a current project format; the 2021 branch already added Swift and a bridging header to this one.
- A matching CMake custom target, as in `shell_integration/MacOSX/CMakeLists.txt:15-27`. Pass `ARCHS`, the version and the branding ids. Today the extension version is hardcoded to `1.0` (`FinderSyncExt/Info.plist:21-26`).
- `Info.plist`:
  - `NSExtensionPointIdentifier = com.apple.fileprovider-nonui`
  - `NSExtensionPrincipalClass`
  - `NSExtensionFileProviderDocumentGroup` set to the App Group
  - `NSExtensionFileProviderSupportsEnumeration`
- If the extension must run libsync/Qt code, linking Qt into a sandboxed extension is a large new build path. The alternative is a thin Swift extension that proxies everything to the main app.

**Entitlements and signing**
- The extension must be sandboxed and in the App Group, as the Finder extension already is.
- **The main app also needs entitlements for the first time:** at least `com.apple.security.application-groups`, to share the group container and to own the domain through `NSFileProviderManager`. It can stay unsandboxed. It will also need hardened runtime, which Craft presumably already applies.
- The App Group id should carry the team prefix. On recent macOS, a group the app is not entitled to can trigger a privacy prompt, and the current empty-prefix dev group (`com.owncloud.desktopclient`) would not be valid. Ad-hoc dev builds would need a real team or a documented workaround.
- If keychain sharing is wanted, Developer ID provisioning profiles have to be embedded.
- All of this lives in the external Craft blueprint, which has to sign the `.appex` with its own entitlements before the app, then notarise. Someone must sort out the conflicting team IDs (`9B5WD74GWJ` vs `4AP2STM4H5`).

**IPC**
- NSConnection/DO is deprecated and synchronous. The recommended options are NSXPCConnection or `NSFileProviderServiceSource` (`NSFileProviderManager.getService…`), or the group-container Unix socket from the local-socket branch.
- The socket API's line protocol (`SyncClientProxy.m:92-148`) could be reused as the payload format.

**Runtime**
- Domains are registered from the main app with `NSFileProviderManager.add(domain)`; there is no `pluginkit` step as with the Finder extension.
- A new `Vfs::Mode` and a `src/plugins/vfs/<mac>` plugin, deployed by `add_vfs_plugin` into `Contents/PlugIns`.
- `FolderMan::ensureFilesystemSupported` already requires APFS on macOS (`src/gui/folderman.cpp:527-538`).

**Blockers**
1. The extension must be sandboxed while the main app is not. Account config, sync journals (`AppConfigLocation`) and keychain items all sit outside the extension's reach, so either everything moves into the group container or the extension relies entirely on the main app over IPC.
2. qtkeychain has no keychain access-group support.
3. Signing, entitlements and notarisation for the main app are not in this repo, and the new extension is only partly covered by CI: it would be built ad-hoc signed, never run.
