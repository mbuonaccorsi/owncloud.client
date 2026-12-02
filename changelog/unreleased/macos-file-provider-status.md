Enhancement: Show the state of macOS virtual files in the client

For accounts that use the macOS File Provider, each Space's row now shows
whether its files can be served: offline, an error, paused, or switched off in
System Settings. While the provider is switched off, the account shows a notice
with a button that opens the right System Settings pane. Pausing a Space makes
Finder's requests for it fail until it is resumed. Signing out and quitting the
client disconnect the account's location in Finder with the reason, and it
reconnects on its own after signing in or starting the client again.

https://github.com/owncloud/client/issues/12196
