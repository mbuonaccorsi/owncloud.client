# Networking and server API layer: what a macOS File Provider could reuse

**Repo:** master at `a0eb60333`. Read-only exploration; paths are relative to the repository root.

## 1. Network stack

Core classes:
- **AccessManager** (`src/libsync/accessmanager.cpp:61-119`) subclasses QNetworkAccessManager. It adds User-Agent, `Accept`, `Accept-Language` and `X-Request-ID`/`Original-Request-ID` headers. It turns redirects off (they trigger the ConnectionValidator), keeps HTTP/2 off unless `OWNCLOUD_HTTP2_ENABLED=1`, and adds custom trusted CA certificates.
- **Account** (`src/libsync/account.h:59`):
  - `setCredentials()` (`account.cpp:225-262`) creates the access manager from the credentials (`createAccessManager()`), attaches a QNetworkDiskCache, and wires the credential signals `fetched`, `authenticationStarted` and `authenticationFailed` to the JobQueue's unblock, block and clear.
  - `sendRawRequest()` (`account.cpp:284-300`) is the single path to the network.
  - The constructor (`account.cpp:55-85`) creates cache directories under `QStandardPaths::CacheLocation/accounts/<uuid>` and a `GraphApi::SpacesManager`.
  - `davPath()` returns `/remote.php/dav/files/<user>/` (`account.cpp:111-114`). For oCIS, jobs instead use each space's own WebDAV URL as the base URL.
- **AbstractNetworkJob** (`src/libsync/abstractnetworkjob.h:47`):
  - `sendRequest()` (`.cpp:127`) puts the job in the account JobQueue while authentication is in progress (`.cpp:157`).
  - `slotFinished()` (`.cpp:186-231`): on a 401, it calls `credentials()->stillValid()` and then `account->invalidCredentialsEncountered()`, and the job is queued for retry once the token is refreshed (`.cpp:197-203`). Unsupported redirects are retried too.
  - The default timeout is 5 minutes (`abstractnetworkjob.h:117`).
- **JobQueue** (`src/libsync/jobqueue.cpp:31-95`): block, unblock (retries the queued jobs) and clear (aborts them).

Jobs by operation:

| Operation | Class | Location | Standalone? |
|---|---|---|---|
| List (PROPFIND, Depth 0 or 1) | `PropfindJob(account, baseUrl, path, Depth)` plus `setProperties()` | `networkjobs.h:74-111`, `networkjobs.cpp:218,238` | Yes. Emits `directoryListingIterated(name, QMap props)`. Parser: `LsColXMLParser` (`networkjobs.cpp:116`) |
| Etag check | `RequestEtagJob` | `networkjobs.h:172`, `.cpp:35` | Yes |
| Download | `GETFileJob(account, baseUrl, path, QIODevice*, headers, expectedEtagForResume, resumeStart)` | `propagatedownload.h:28-83`, `.cpp:86,108` | Yes. Writes to any QIODevice, so "download to path X" means opening a QFile at X. Supports resume through Range plus the expected etag |
| Upload, simple PUT | `PUTFileJob(account, baseUrl, path, unique_ptr<QIODevice>, headers)` | `putfilejob.h:28`, `.cpp:25` | Yes |
| Create folder (MKCOL) | `MkColJob` | `networkjobs.h:152`, `.cpp:54` | Yes. Reply has an `OC-FileId` header (`propagateremotemkdir.cpp:110`) |
| Move or rename | `MoveJob(account, url, path, destination, headers)` | `propagateremotemove.h:25`, `.cpp:31` | Yes |
| Delete | `DeleteJob` | `propagateremotedelete.h:25`, `.cpp:27` | Yes |
| Generic HTTP / JSON | `SimpleNetworkJob`, `JsonJob`, `JsonApiJob` | `networkjobs.h:191-220`, `networkjobs/jsonjob.h:25,62` | Yes |
| TUS upload | none: the logic is inside `PropagateUploadFileTUS` | `propagateuploadtus.cpp` | **No** |

What is not standalone:
- The full download and upload flows, `PropagateDownloadFile` (`propagatedownload.h:128`), `PropagateUploadFile` and `PropagateUploadFileTUS`, are `PropagateItemJob`s. They need an `OwncloudPropagator`, a `SyncFileItem` and a `SyncJournalDb`. Resume state goes through `_journal->setUploadInfo` and `setDownloadInfo`.
- Upload selection (`owncloudpropagator.cpp:349-356`): TUS when `capabilities().tusSupport().isValid()`, otherwise PropagateUploadFile, which is a single PUT with `OC-Total-Length` (`propagateuploadfile.cpp:68,88`). There is no chunking-NG.
- TUS is put together from SimpleNetworkJobs:
  - POST with creation-with-upload and `Upload-Metadata` (`propagateuploadtus.cpp:72-87`)
  - PATCH for each chunk (`:131-165`)
  - HEAD to recover after a timeout (`:123`, `:192`)
  - takes `Location` from the POST reply (`:208`)
  - on completion, uses `OC-FileID` from the reply, or falls back to a Depth 0 PROPFIND for `oc:fileid`, `oc:permissions` and `getetag` (`:259-284`)
- Logic that lives in the propagator classes and would need extracting:
  - checksum checks (download side: `PropagateDownloadFile`)
  - `If-Match`, `X-OC-Mtime` and conflict headers (`propagateuploadcommon.cpp:318-339`)
  - handling of 412 Precondition Failed (`propagateuploadcommon.cpp:250`)

Requirements for using the standalone jobs: an `Account*` that has credentials set. `AbstractNetworkJob::slotFinished` dereferences `account->credentials()` (`abstractnetworkjob.cpp:197`). They also need a running Qt event loop on the Account's thread; all jobs are asynchronous and report through signals.

## 2. Authentication

- OAuth2/OIDC is the only method. Basic auth (`HttpCredentials`) has been removed.
- The concrete class `Credentials` is in the **GUI library** (`src/gui/creds/credentials.h:34`, `OWNCLOUDGUI_EXPORT`). libsync has only `AbstractCredentials` (`src/libsync/creds/abstractcredentials.h:32`), plus `FakeCredentials` in tests.
- The Bearer header is added in `CredentialsAccessManager::createRequest` (`src/gui/creds/credentials.cpp:69`). The `DontAddCredentialsAttribute` request attribute turns it off.
- Where tokens live:
  - The access token is in memory only (`credentials.h:92`).
  - Only the refresh token is saved, through QtKeychain (`persist()` at `credentials.cpp:383`; read in `fetchCredentialsFromKeychain` at `:144`).
  - Keychain service = `Theme::appName()`. Key = `<app>_credentials:<host>:<accountUuid>:http/oauthtoken` (`src/libsync/creds/credentialmanager.cpp:24-56`, write at `:77`, read at `:200`).
  - CredentialManager also keeps an index of keys in QSettings under `Credentials/<scope>` (`credentialmanager.cpp:171`).
- Refresh: `Credentials::refreshAccessToken()` and `refreshAccessTokenInternal()` (`credentials.cpp:193-201`, `:291-304`) create an `AccountBasedOAuth`.
  - `AccountBasedOAuth::refreshAuthentication` (`src/gui/creds/oauth.cpp:518-586`) runs CheckServer, then `.well-known/openid-configuration` (`oauth.cpp:44`, `:487-510`), then POSTs `grant_type=refresh_token` to the token endpoint.
  - Client id and secret come from `AppConfig().openIdConfig()` and are sent with client_secret_basic or client_secret_post (`oauth.cpp:329-339`).
  - Retries are handled in `handleRefreshError` (`credentials.cpp:203-245`).
- Interactive login (`askFromUser`, `credentials.cpp:306-322`) uses `RequestAuthenticationController`, a GUI modal, and the system browser. The redirect comes back to a localhost `QTcpServer` (`oauth.cpp:88-121`, `:363-367`).

What stops a second process from authenticating:
1. **Refresh-token rotation logs the user out.** When the server answers `invalid_grant` or `invalid_request`, the refresh token is cleared (`oauth.cpp:542-543`). That leads to `handleRefreshSuccess` ("Refresh job succeeded but refreshToken is empty, log out", `credentials.cpp:254`), then `finishFailedRefresh()` and `forgetSensitiveData()` (`:267-269`, `:371-376`). That **deletes the keychain entry** and logs the user out. Two processes refreshing from the same stored refresh token will invalidate each other, so exactly one process must own refreshing.
2. **No keychain access group.** QtKeychain is used without one (no `kSecAttrAccessGroup` anywhere in src). A sandboxed extension would need the `keychain-access-groups` entitlement plus code changes to use it.
3. **Account config location.** Account definitions (URL, user, uuid, approved certificates) are read by the GUI `AccountManager` from QSettings (`src/gui/accountmanager.cpp:100-115`, `:184-187`, `:235-253`). The file lives under `QStandardPaths::AppConfigLocation` (`src/libsync/configfile.cpp:209-214`). A sandboxed process resolves that path inside its own container unless an app group is used.
4. **Login can't run in an extension.** Interactive login needs a browser and a localhost listener, and should stay in the main app.
5. **Weight.** libsync links Qt::Widgets and Qt::QuickControls2 (`src/libsync/CMakeLists.txt:89-95`), and `CredentialManager` depends on the `Theme` singleton. That is heavy for an app extension.

## 3. oCIS Spaces

- Discovery: the `Drives` job is `GET /graph/v1.0/me/drives` (`src/libsync/graphapi/jobs/drives.cpp:31-49`). It parses into the generated OpenAPI type `OAIDrive` and drops drives of type "mountpoint", because shares come through the Share Jail.
- `SpacesManager::refresh` (`src/libsync/graphapi/spacesmanager.cpp`):
  - runs on `Account::credentialsFetched` and on a 30s single-shot timer (`refreshTimeoutC`), restarted after each reply;
  - skips trashed drives;
  - emits `spaceAdded`, `spaceChanged`, `spacesAdded`, `spacesRemoved` and `spaceAboutToBeRemoved`.
- `Space` (`src/libsync/graphapi/space.cpp:122-140`):
  - `id()` = `drive.root.id`
  - `webDavUrl()` = `drive.root.webDavUrl`
  - `eTag()` = `drive.etag`
  - `displayName()`, `quota()`, `getSpecialItems()` are also available.
- **One Space = one sync folder.** `FolderDefinition(space->webDavUrl(), space->id(), displayName)` (`src/gui/folderman.cpp:356`; `src/gui/folder.h:58`, `:103`, `:110`). The space's WebDAV URL is the base URL passed to every job and to the SyncEngine. `Folder::remoteUrl()` = `webDavUrl + remotePath` (`folder.h:252`).

PROPFIND properties requested by `DiscoverySingleDirectoryJob` (`src/libsync/discoveryphase.cpp:277-296`, parsed in `propertyMapToRemoteInfo` at `:320-360`), with how each fits an NSFileProviderItem:

| Property | Parsed into | NSFileProviderItem use |
|---|---|---|
| `resourcetype` | `isDirectory` | `contentType` (folder or file) |
| `getlastmodified` | `modtime` | `contentModificationDate` |
| `getcontentlength` | `size` | `documentSize` |
| `getetag` | `etag` (normalized) | `itemVersion` (content and metadata) |
| `oc:id` | `fileId` | `itemIdentifier`: stable across rename and move; the root maps to `Space::id()` |
| `oc:permissions` | `RemotePermissions` | `capabilities`: W/D/N/V/C/K (`src/common/remotepermissions.h:43-55`) map to allowsWriting / Deleting / Renaming / Reparenting / AddingSubItems |
| `oc:checksums` | `checksumHeader` | verifying downloaded content |
| `oc:share-types` | sets the `IsShared` permission bit | decoration or `isShared` |
| `oc:downloadURL`, `oc:dDC` | direct download URL and cookies | — |
| `oc:data-fingerprint` (root only) | detects a server restored from backup | — |

Gaps:
- **parentItemIdentifier** is not a property. You get it from the first entry of a Depth 1 response, which is the folder itself. Discovery currently reads only that entry's permissions and data-fingerprint (`discoveryphase.cpp:357-372`), so it would also need to keep the folder's `oc:id`.
- **Property name mismatch.** TUS completion asks for `oc:fileid` rather than `oc:id` (`propagateuploadtus.cpp:262`).
- **External storage.** Items inside external storage have their `M` permission rewritten to `m` (`discoveryphase.cpp:380-386`).

## 4. Change detection

- The codebase has **no** delta API, sync-token, `REPORT sync-collection`, notify_push, SSE or websocket handling. I searched src/ for all of these and found nothing.
- What exists is etag polling:
  - SpacesManager polls `/me/drives` every 30s, so each space's root etag arrives with the drive list.
  - On `spaceChanged`, `ETagWatcher::slotSpaceChanged` and `updateEtag` (`src/gui/scheduling/etagwatcher.cpp:34-41`, `:88-103`) compare the drive etag with the root etag recorded by the last sync (`SyncEngine::rootEtagDiscovered`, `:69-78`). If they differ, the watcher emits `requestEnqueueFolder`, wired in `src/gui/scheduling/syncscheduler.cpp:151`.
  - The sync then walks the tree, skipping subtrees whose folder etag matches the journal (`src/libsync/discovery.cpp:553`, `:958`; `RequestEtagJob`).
  - There is a separate full local discovery timer (`syncscheduler.cpp:125-129`).
- Connection checks are skipped when the last successful etag check is newer than the poll interval. The interval is the server's `core.pollinterval` capability (`capabilities.cpp:60`) or the `remotePollInterval` setting, default 30s (`configfile.cpp:100`, `:325-370`; `src/gui/accountstate.cpp:383-391`).
- What this means for `enumerateChanges(from: syncAnchor)`: the anchor would have to be made up locally, for example space root etag plus a local generation counter. Answering "what changed" would need an etag-pruned PROPFIND walk compared against a saved item database, which is in effect a SyncJournalDb. That favours keeping this logic in the main app, which already has it. I believe oCIS has an SSE notification endpoint, but this client doesn't use it and I haven't checked it.

## 5. Capabilities relevant to VFS

All in `src/libsync/capabilities.cpp`. They are fetched from `ocs/v2.php/cloud/capabilities` by `FetchServerSettings` (`src/gui/fetchserversettings.cpp:49-65`), which then fetches `ocs/v2.php/cloud/user` (`:76`).
- **Checksums:** `checksums.supportedTypes` (`:76-85`) and `checksums.preferredUploadType`, default SHA1, overridable by `OWNCLOUD_CONTENT_CHECKSUM_TYPE` (`:87-105`).
- **TUS:** `files.tus_support` with version, resumable, extension list, `max_chunk_size` and `http_method_override` (`:29`, `:184-199`). The upload code asserts the `creation-with-upload` extension (`propagateuploadtus.cpp:74`).
- **Chunking:** no chunking-NG capability or code. Only `dav.httpErrorCodesThatResetFailingChunkedUploads` (`:133-141`).
- **Spaces:** `spaces.enabled`, `has_multiple_personal_spaces`, version (`:202-214`).
- **Versioning:** `files.versioning`, a bool only (`:148`). There is no versions API client.
- **Locking:** not parsed, and no LOCK requests exist anywhere in src.
- **Also useful:**
  - `dav.invalidFilenameRegex` (`:143`) and `files.blacklisted_files` (`:159`): File Provider could use these to validate names.
  - `files.privateLinks` (`:123`).
  - `files.app_providers` for "open in web" (`:32`, `:217-238`).

## 6. owncloudcmd (removed)

`src/cmd` was **deleted** in commit `dc63b686f` ("[DC-46] feat: drop command line client (#12162)", May 2025). `owncloudcmd.desktop.in` is left over at the repo root. I read the last version with `git show dc63b686f^:src/cmd/cmd.cpp`. It set up:
1. A plain `QCoreApplication` with no GUI (`:394`), and logging through `Logger`.
2. `Account::create(uuid)`, with credentials from `HttpCredentialsText`, a Basic-auth class that no longer exists. Plus `QNetworkProxy` settings and a `--trust` option for certificates (`:190-262`).
3. `CheckServerJobFactory`, then a `JsonApiJob` for `ocs/v1.php/cloud/capabilities` and `setCapabilities`, then a server support level check, then a `JsonApiJob` for `cloud/user` and `setDavUser`/`setDavDisplayName` (`:434-480`).
4. `SyncJournalDb(<localdir>/<dbname>)`, a selective-sync fixup, `SyncOptions` with `VfsPluginManager::createVfsFromPlugin(Vfs::Off)`, then `SyncEngine(account, url, localDir, remotePath, db)` (ctor: `src/libsync/syncengine.h:55`), the exclude list, and `SyncEngine::minimumFileAgeForUpload = 0` (`:131-185`).

A headless helper today would additionally need:
- a **non-GUI OAuth credentials class**, because `Credentials` is in the GUI library and there is no headless replacement;
- access to the stored refresh token;
- a `SpacesManager` refresh to find each space's WebDAV URL.

The GUI's present-day connection setup is `ConnectionValidator` (`src/gui/connectionvalidator.cpp:119-238`) plus `FetchServerSettings`.

## Assessment: driving these jobs from IPC requests sent by a File Provider extension

**Option A: thin proxy, where the extension asks the main app over IPC. Moderate effort. Recommended.**
- **Reads are easy.** List, download to a path, create folder, move and delete are each a thin wrapper around `PropfindJob`, `GETFileJob`, `MkColJob`, `MoveJob` or `DeleteJob` on the existing `Account`. That Account already handles the bearer token, approved certificates, queueing during refresh and retry after a 401.
- **Thread hop.** IPC handlers must move onto the Account's thread (`QMetaObject::invokeMethod`), because jobs run on the main Qt event loop.
- **Upload needs real work.** The TUS logic (`PropagateUploadFileTUS`) and the checksum, If-Match and conflict logic (`PropagateUploadCommon`) depend on OwncloudPropagator, SyncFileItem and SyncJournalDb. They would have to be pulled out into a reusable upload job with its own resume state.
- **Same for downloads.** Checksum checks for downloads would also need pulling out of `PropagateDownloadFile`.
- **Change tracking.** Item and anchor state for enumeration needs a saved database. The SyncJournalDb schema and the discovery code are the nearest building blocks.
- **One owner per space.** A space must not be managed by both File Provider and a Folder/SyncEngine at the same time.
- **IPC precedent.** The Finder extension already talks to the app through an NSConnection socket API (`src/gui/socketapi/socketapisocket_mac.mm:251-263`).
- **Cost.** The main app must be running for the extension to work.

**Option B: the extension talks to the server itself. Hard and risky.**
- OAuth refresh, keychain access (no access group today), account config (QSettings outside the sandbox container), approved certificates and capabilities would all have to be duplicated or shared.
- Above all, two independent token refreshers will trigger the rotation logout described in section 2.
- Reusing libsync inside the appex also pulls in Qt Widgets and QuickControls2.

**Option C: hybrid, if transfers inside the extension are wanted** (for example NSURLSession background transfers that keep running when the app is busy).
- The main app stays the only process that refreshes tokens and reads the keychain.
- It hands short-lived access tokens, space WebDAV URLs and capabilities to the extension over IPC.
- The extension does only the HTTP transfers itself.
- This avoids the token race but still duplicates the TUS and checksum logic in Swift.
