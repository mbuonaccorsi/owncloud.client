Enhancement: Add virtual files on macOS with Apple's File Provider

On macOS, an account can now show its Spaces in Finder under Locations and
download files only when they are opened, instead of synchronizing them to a
local folder. Files created, changed, renamed, moved or deleted there are sent
to the server, and changes on the server appear after the next check of the
account's Spaces. When the same file was changed on both sides, the local
version is kept as a conflict copy. .DS_Store files, Office and LibreOffice
lock files, ignored names, packages and symbolic links stay local. The option
is offered, not preselected, when adding an account. It works while the client
is running. Recent macOS versions start the provider switched off, so it has
to be switched on once in System Settings. The feature is experimental and built only with
BUILD_FILE_PROVIDER=ON.

https://github.com/owncloud/client/issues/12196
