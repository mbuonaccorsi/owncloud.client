# Virtual files on macOS: behaviour and limits

This page describes what the macOS virtual files mode does for the user: the client shows an
account's files in Finder through Apple's File Provider and downloads them when they are opened.
How it is built and tested is in [developer-guide.md](developer-guide.md).

The feature is experimental. It exists only in builds made with `BUILD_FILE_PROVIDER=ON`; in
other builds nothing on this page appears. This page describes the state after Wave 4 of the
work (commit `b2eb49f54`). Where a later package changes something, the text says what happens
today first, then adds a note in the form *(changes with W4-J: …)* or *(changes with W5-A: …)*
naming the package and the change.

## Contents

- [What virtual files mode does](#what-virtual-files-mode-does)
- [Turning it on](#turning-it-on)
- [Working with the files](#working-with-the-files)
- [Conflicts and name collisions](#conflicts-and-name-collisions)
- [What stays local](#what-stays-local)
- [Status in the client](#status-in-the-client)
- [Pause, sign-out, quit](#pause-sign-out-quit)
- [Switching an account between the two modes](#switching-an-account-between-the-two-modes)
- [Removing a Space or an account](#removing-a-space-or-an-account)
- [Current limits](#current-limits)

## What virtual files mode does

- Each account appears once in Finder under **Locations**, named
  `<your display name> – <server host>`. Its Spaces are the folders inside it. The files live in
  `~/Library/CloudStorage/`, in a folder macOS names after the app and the account.
- Folders and files appear without being downloaded. A file is downloaded when an application
  opens it, and macOS may remove downloads again when the disk runs low. Finder offers its own
  "Download Now" and "Remove Download". Removing a download and fetching the file again was
  verified through the test probe's eviction command; Finder's menu itself has not been checked
  by hand yet.
- Files you create, change, rename, move or delete in that location are sent to the server.
  The client confirms each change only after the server accepted it; until then Finder shows
  the item as waiting to upload.
- Changes made on the server (by you elsewhere, or by others) appear after the client's next
  check of the account's Spaces, which runs every 30 seconds, plus the time to read the changed
  folders.
- A Space's folder in Finder keeps the name it got when it first appeared, even if the Space is
  renamed on the server later. Two Spaces with the same name get "Name" and "Name (2)".
- The classic synchronized folders and Finder Sync's status icons are not used for these
  accounts; Finder shows its own cloud status icons.

## Turning it on

1. When adding an account, choose **"Sync and download files as you use them (saves hard
   drive space)"** on the advanced settings page. On macOS this option is offered but not
   preselected (unless the branding forces it). With it selected, no download location is
   needed; the field is disabled.
2. Every Space of the account is added and appears in Finder.
3. **On recent macOS versions the provider starts switched off** (observed on macOS 27; the
   client supports macOS 14.4 and newer, where this and the menu path below may differ). If the
   files don't appear, or the client shows "Switched off in System Settings", switch it on once
   in **System Settings → General → Login Items & Extensions → File Providers** (the path on
   macOS 27). The account's folder list then shows the notice "Finder access for this account is
   switched off in System Settings: its files can't be opened or synchronized until you switch
   it on." with an **Open System Settings** button, which opens System Settings. The setting
   is kept.
4. Run the app from the Applications folder. macOS refuses virtual files for an app run from a
   quarantined location; the client then reports that the app should be moved to the
   Applications folder.

An existing account can be switched later, see
[Switching an account](#switching-an-account-between-the-two-modes).

Spaces added to an account that uses virtual files with **"Add new Space sync…"** become virtual
too: choosing the Space is the only step, there is no local folder or "choose what to sync" page.
"Show in Finder" on a folder opens its location under CloudStorage.

## Working with the files

| You do | What happens |
|---|---|
| Open a file | It is downloaded, and checked against the checksum the server sends with it, if any. |
| Create a file or folder | It is uploaded or created on the server. |
| Edit a file | The new content is uploaded, unless the server's copy changed meanwhile (see [Conflicts](#conflicts-and-name-collisions)). |
| Rename or move within a Space | The item is moved on the server. |
| Move between two Spaces | Refused: copy the item instead. |
| Delete a file | It is deleted on the server (into the server's trash where the server has one). Refused if the file changed on the server meanwhile: the server's version comes back. |
| Delete a folder | Deleted on the server when everything in it is known to the client and unchanged. Otherwise refused and its contents come back. A folder that was never opened can't be deleted until it has been opened once *(changes with W5-A: the client lists such a folder itself during the delete)*. |
| Change only the modification date, Finder tags or extended attributes | Kept on this Mac only. A new modification date reaches the server with the next content upload. |
| Rename, move or delete a Space's own folder, or create something next to the Space folders | Not possible. |
| Change a read-only item (a share without write permission) | Finder doesn't allow it. |
| "Always Keep Downloaded" in Finder's menu | Shown, but the client answers that it is not supported yet *(changes with W5-A: pins the item and downloads it)*. |

## Conflicts and name collisions

Nothing is overwritten silently. Conflict copies use the client's usual pattern,
`name (conflicted copy <date> <time>).ext`, so they look the same as with synchronized folders.

- **You and someone else changed the same file.** Your version is uploaded next to the original
  as a conflict copy, and the original on your Mac is replaced with the server's version. On
  recent macOS versions the system may instead keep your version as a copy itself. If both
  versions have the same content, nothing is copied.
- **You create a file whose name already exists on the server**, with the same content: the
  existing file is simply taken over. A folder created with the name of an existing server
  folder is merged with it.
- **You create a file whose name already exists on the server, with different content.**
  **Today the client reports a name collision, and macOS resolves it by renaming the file that
  is already on the server** (for example to `name 2.txt`), which may be another user's file.
  Avoid creating files under names that already exist on the server until this is fixed.
  *(changes with W4-J: your file is uploaded under the conflict name and renamed to it on your
  Mac, and the server's file keeps its name; that the server's file stays untouched is not yet
  verified live.)*
- **You rename or move an item onto a name that already exists** in the target folder: today
  the client reports a name collision and macOS decides how to resolve it; what it does in
  that case has not been observed. *(changes with W4-J: the moved item gets the conflict name
  there.)*
- **You edit a file that was deleted on the server**: it is uploaded again as a new file, if its
  folder still exists.
- **You delete a file that was changed on the server**: the deletion is refused and the server's
  version reappears.
- **Two names on the server differ only by case or Unicode normalisation** (for example
  `Report.txt` and `report.txt`): macOS can't show both in one folder, so the second one is
  not shown. The client only logs this.

## What stays local

These are never uploaded and exist only on this Mac:

- `.DS_Store`, Microsoft Office lock files (`~$name`) and LibreOffice lock files
  (`.~lock.name#`).
- Names matched by the client's ignored-files list.
- Packages (bundles such as `.app` or some document formats that are folders on disk), symbolic
  links, and other files that are not regular files.

## Status in the client

The account's folder list shows one row per Space:

| Status | Meaning |
|---|---|
| Synchronized (success) | The Space is served. The client shows no progress for transfers in this mode; Finder shows them. |
| Paused | You paused the Space (see below). |
| Offline, "The server is not reachable" (or the reason the client got) | The server can't be reached; requests from Finder fail until it is back. |
| Error, "The folder's files can't be served" (or the reason) | Something went wrong for this Space. |
| Error, "Switched off in System Settings" | The provider is switched off; see [Turning it on](#turning-it-on). |
| Unavailable, "The folder has been disabled or removed from the server" | The Space is gone on the server. |

Pause and unavailability take precedence over what the provider reports.

## Pause, sign-out, quit

- **Pause** a Space with "Pause sync" on its row: Finder's requests for that Space fail until
  you choose "Resume sync". The account's other Spaces keep working.
- **Sign-out** (or the client waiting for you to sign in again): the account's location in
  Finder is disconnected with the reason "Signed out of `<server host>`", and requests fail.
  After you sign in, it reconnects and the system retries on its own.

### While the app is not running

After a normal quit Finder shows "`<app name>` is not running". Files already downloaded stay
readable and folders already listed stay browsable. Opening a file that isn't downloaded,
listing a new folder and uploading changes fail until the app runs again; the client reconnects
on its own when it starts. After a crash Finder waits about 10 seconds for the app before a
request fails. The app is normally started at login; keep it running to use virtual files.

## Switching an account between the two modes

The switch is in the account's folder list. It is offered when the build has virtual files and
works for the whole account: an account uses virtual files for all its Spaces or for none.

### "Use virtual files for this account"

1. Confirm the dialog. Before switching, the client synchronizes every folder of the account one
   last time, then waits for the folders to stay quiet.
2. It refuses to start while the account is not connected, or while a folder is paused, no
   longer on the server, or can't be synchronized. While it runs, the button reads **"Cancel
   switching to virtual files"**.
3. If a folder can't be synchronized completely, or files change meanwhile, **nothing is
   switched** and the client says why.
4. When it succeeds, every Space of the account appears in Finder under Locations. The old local
   folders are **kept as they are, but no longer synchronized**. Hidden files, ignored files and
   conflict copies in them were never uploaded and exist only there; the final message lists the
   folders and the ignored files and conflict copies it found. Delete the old folders yourself
   once you no longer need them.

### "Stop using virtual files"

**Before you switch, make sure nothing is waiting to upload:** Finder must show no pending
uploads in the account's location. Changes that were not uploaded yet may be lost (see below).

1. Confirm the dialog. Each Space that was shown in Finder gets a synchronized folder again,
   under the account's sync folder (created if the account never had one), and all its files
   are downloaded. Spaces that weren't shown stay unsynchronized.
2. The account's location disappears from Finder. The Spaces are removed one after the other.
   Only when the last one goes does the client ask macOS to keep changes that were not uploaded
   yet in a separate folder, and whether macOS does so has not been verified. Changes waiting in
   the other Spaces are not protected that way and may be lost; this is being investigated.
   If macOS keeps something, the client writes the folder's path to its log *(changes with W5-D:
   the client shows that location in a message)*.
3. It is refused if this version of the client can't load the macOS File Provider, or if some
   of the account's Spaces could not be loaded (restart the client, then try again).
4. Spaces that could not be added are named in the final message; add them with
   "Add new Space sync…".

## Removing a Space or an account

**Before removing a Space's folder sync or an account, make sure nothing is waiting to
upload:** Finder must show no pending uploads in that Space.

- **Removing a Space's folder sync** removes its folder from Finder. Changes in it that were not
  uploaded yet are not kept anywhere and may be lost; this is being investigated.
- **Removing the last Space or the account** removes the account's location. The client asks
  macOS to keep changes that were not uploaded yet in a separate folder (not yet verified to
  work) and writes that folder's path to its log *(changes with W5-D: the client shows it in a
  message)*.

## Current limits

- Works only while the client runs (see [above](#while-the-app-is-not-running)).
- "Always Keep Downloaded" and "Free up space" are not available yet *(changes with W5-A and
  W5-D: Finder's action and the folder row's actions work)*. Finder's own "Download Now" and
  "Remove Download" are available.
- An interrupted upload starts over; large uploads are not resumed after a network drop or a
  restart *(changes with W5-B: large uploads resume where the server supports it)*. Interrupted
  downloads always start over.
- A name collision on create or rename can make macOS rename the file already on the server
  *(changes with W4-J)*, see [Conflicts](#conflicts-and-name-collisions).
- Removing a Space or switching back to synchronized folders may lose changes that were not
  uploaded yet, see [above](#removing-a-space-or-an-account).
- Packages and symbolic links are not uploaded.
- An account can't mix virtual Spaces and synchronized folders.
- The client shows no transfer progress for virtual files; Finder does.
- Names that clash by case or normalisation are hidden without a message in the client.
- Finder tags and extended attributes are not synchronized.
- If the client's settings are deleted while an account still uses virtual files, its location
  stays in Finder; the client does not clean it up.
