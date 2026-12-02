Enhancement: Resume large uploads of macOS virtual files

For accounts that use the macOS File Provider, a new file larger than one
upload chunk is uploaded with TUS when the server offers it. An upload that a
network drop or a restart of the client interrupted continues where it stopped
when macOS offers the file again, instead of starting over. Changes to
existing files and small files are still uploaded in one request.

https://github.com/owncloud/client/issues/12196
