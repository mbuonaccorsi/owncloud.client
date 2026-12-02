Enhancement: Switch a macOS account between virtual and synchronized files

An account's folder list now offers "Use virtual files for this account" and
"Stop using virtual files" in builds with the macOS File Provider. Switching to
virtual files first synchronizes every folder one last time and switches
nothing if that is incomplete or files change meanwhile; the old local folders
are kept, no longer synchronized. Switching back creates synchronized folders
for the Spaces that were shown in Finder and downloads them; make sure nothing
is waiting to upload first, since only the removal of the last Space asks
macOS to keep changes that were not uploaded yet. An account uses one mode for
all its Spaces.

https://github.com/owncloud/client/issues/12196
