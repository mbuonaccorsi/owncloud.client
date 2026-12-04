Enhancement: Show where macOS kept changes that were not uploaded yet

When the client removes an account's virtual files from Finder (switching back
to synchronized folders, removing the account or its last Space), it asks macOS
to keep the changes that were not uploaded yet in a separate folder. The
account's page now shows each such folder, with when it happened, a "Show in
Finder" button and a "Dismiss" button; for a removed account they are shown
with the other accounts. The notices are kept until they are dismissed.
Removing one Space while others stay now first uploads what is waiting in it.
An interrupted Space removal is finished when the client starts again; an
interrupted account removal is not.

https://github.com/owncloud/client/issues/12196
