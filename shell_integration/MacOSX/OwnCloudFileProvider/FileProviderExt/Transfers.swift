// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import os

/// Transfers between the app and the extension's files: the app reads or writes
/// a FileHandle the extension opened; the extension owns the file and its
/// Progress, which the app drives through transferProgress.
///
/// Every call carrying contents (fetchContents, createItem, modifyItem) is a
/// transfer with a new transfer id: cancelling its Progress ends a wait for the
/// app at once, or asks the app to cancelTransfer, which then answers the call
/// with Cancelled.
final class Transfers: @unchecked Sendable {
    private let backend: BackendConnection
    private let temporaryDirectory: () throws -> URL
    private let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "FileProviderExt", category: "transfers")

    private let lock = NSLock()
    private var progresses: [String: Progress] = [:]

    /// temporaryDirectory: where downloads are written (NSFileProviderManager.temporaryDirectoryURL()).
    init(backend: BackendConnection, temporaryDirectory: @escaping () throws -> URL) {
        self.backend = backend
        self.temporaryDirectory = temporaryDirectory
    }

    /// fetchContents: downloads into a new temporary file and completes with it and the item the app wrote.
    func download(_ identifier: NSFileProviderItemIdentifier,
                  version requestedVersion: NSFileProviderItemVersion?,
                  completionHandler: @escaping (URL?, NSFileProviderItem?, Error?) -> Void) -> Progress {
        // a non-empty content version, else the current one
        let contentVersion = requestedVersion.flatMap { $0.contentVersion.isEmpty ? nil : $0.contentVersion }

        return start { [self] transferId, progress in
            let file: URL
            let handle: FileHandle
            do {
                (file, handle) = try makeFile(named: "download-\(transferId)")
            } catch {
                logger.error("cannot create a file to download into: \(error.localizedDescription, privacy: .public)")
                completionHandler(nil, nil, ErrorMapping.fileProviderError(error))
                return
            }

            do {
                let dictionary: [AnyHashable: Any] = try await backend.withBackend { proxy, finish in
                    // cancelled while waiting for the connection: the app never heard of it
                    guard !progress.isCancelled else {
                        finish(.failure(ErrorMapping.fileProviderError(code: .cancelled)))
                        return
                    }
                    proxy.fetchContents(forIdentifier: identifier.rawValue, requestedVersion: contentVersion,
                                        destination: handle, transferId: transferId) { item, error in
                        if let error {
                            finish(.failure(error))
                        } else {
                            finish(.success(item ?? [:]))
                        }
                    }
                }
                guard let item = Item(dictionary: dictionary) else {
                    throw ErrorMapping.fileProviderError(code: .cannotSynchronize)
                }
                try handle.close()
                completionHandler(file, item, nil)
            } catch {
                try? handle.close()
                try? FileManager.default.removeItem(at: file)
                completionHandler(nil, nil, ErrorMapping.fileProviderError(error, itemIdentifier: identifier))
            }
        }
    }

    /// The completion of createItem and modifyItem.
    typealias WriteCompletion = (NSFileProviderItem?, NSFileProviderItemFields, Bool, Error?) -> Void

    /// createItem: sends the template, the raw fields and options, and the contents when fields has them.
    func create(_ template: NSFileProviderItem, fields: NSFileProviderItemFields, contents url: URL?, options: NSFileProviderCreateItemOptions,
                completionHandler: @escaping WriteCompletion) -> Progress {
        let dictionary = Item.dictionary(of: template)
        // what may not exist is the parent the item goes into
        let parent = template.parentItemIdentifier
        return upload(contents: fields.contains(.contents) ? url : nil,
                      mapError: { ErrorMapping.fileProviderError($0, itemIdentifier: parent) },
                      call: { proxy, handle, transferId, reply in
                          proxy.createItem(fromTemplate: dictionary, fields: fields.rawValue, contents: handle, options: options.rawValue,
                                           transferId: transferId, reply: reply)
                      },
                      completionHandler: completionHandler)
    }

    /// modifyItem: sends the item, its base version, the raw changed fields and options, and the
    /// contents when changedFields has them.
    func modify(_ item: NSFileProviderItem, baseVersion: NSFileProviderItemVersion, changedFields: NSFileProviderItemFields, contents url: URL?,
                options: NSFileProviderModifyItemOptions, completionHandler: @escaping WriteCompletion) -> Progress {
        let dictionary = Item.dictionary(of: item)
        let version = Item.dictionary(of: baseVersion)
        let identifier = item.itemIdentifier
        let failsOnConflict: Bool
        if #available(macOS 26.0, *) {
            failsOnConflict = options.contains(.failOnConflict)
        } else {
            failsOnConflict = false
        }
        return upload(contents: changedFields.contains(.contents) ? url : nil,
                      mapError: { ErrorMapping.fileProviderError($0, itemIdentifier: identifier, modifyFailsOnConflict: failsOnConflict) },
                      call: { proxy, handle, transferId, reply in
                          proxy.modifyItem(dictionary, baseVersion: version, changedFields: changedFields.rawValue, contents: handle,
                                           options: options.rawValue, transferId: transferId, reply: reply)
                      },
                      completionHandler: completionHandler)
    }

    /// The app's reply to createItem / modifyItem.
    private struct WriteReply {
        var item: [AnyHashable: Any]
        var remainingFields: UInt
        var shouldFetchContent: Bool
    }

    /// Opens the contents (a handle only for a regular file), makes the call and completes with the app's
    /// reply: its item, remaining fields and shouldFetchContent as they are. The handle is closed before completing.
    private func upload(contents url: URL?, mapError: @escaping (Error) -> Error,
                        call: @escaping (OCFPBackendProtocol, FileHandle?, String,
                                         @escaping ([AnyHashable: Any]?, UInt, Bool, Error?) -> Void) -> Void,
                        completionHandler: @escaping WriteCompletion) -> Progress {
        start { [self] transferId, progress in
            let handle: FileHandle?
            do {
                handle = try url.flatMap { try Self.openContents($0) }
            } catch {
                logger.error("cannot read the contents to upload: \(error.localizedDescription, privacy: .public)")
                completionHandler(nil, [], false, mapError(error))
                return
            }
            if let url, handle == nil {
                logger.info("transfer \(transferId, privacy: .public): no regular file at \(url.path, privacy: .private), sending no contents")
            }

            do {
                let reply: WriteReply = try await backend.withBackend { proxy, finish in
                    // cancelled while waiting for the connection: the app never heard of it
                    guard !progress.isCancelled else {
                        finish(.failure(ErrorMapping.fileProviderError(code: .cancelled)))
                        return
                    }
                    call(proxy, handle, transferId) { item, remainingFields, shouldFetchContent, error in
                        if let error {
                            finish(.failure(error))
                        } else {
                            finish(.success(WriteReply(item: item ?? [:], remainingFields: remainingFields, shouldFetchContent: shouldFetchContent)))
                        }
                    }
                }
                try? handle?.close()
                guard let item = Item(dictionary: reply.item) else {
                    throw ErrorMapping.fileProviderError(code: .cannotSynchronize)
                }
                completionHandler(item, NSFileProviderItemFields(rawValue: reply.remainingFields), reply.shouldFetchContent, nil)
            } catch {
                try? handle?.close()
                completionHandler(nil, [], false, mapError(error))
            }
        }
    }

    /// A handle reading the contents at url; nil when there is no regular file there (a directory,
    /// a package, a symbolic link, a pipe). Throws when url cannot be opened or examined.
    static func openContents(_ url: URL) throws -> FileHandle? {
        func posixError(_ code: Int32) -> Error {
            NSError(domain: NSPOSIXErrorDomain, code: Int(code), userInfo: [NSFilePathErrorKey: url.path])
        }
        // no following a link, no blocking on a pipe
        let fd = open(url.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
        if fd < 0 {
            let code = errno
            if code == ELOOP {
                return nil
            }
            throw posixError(code)
        }
        var info = stat()
        if fstat(fd, &info) != 0 {
            let code = errno
            close(fd)
            throw posixError(code)
        }
        guard info.st_mode & S_IFMT == S_IFREG else {
            close(fd)
            return nil
        }
        _ = fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK)
        return FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    }

    /// From the app (OCFPExtensionProtocol); unknown or finished transfers are ignored.
    func updateProgress(transferId: String, completed: Int64, total: Int64) {
        guard let progress = lock.withLock({ progresses[transferId] }) else {
            return
        }
        progress.totalUnitCount = total
        progress.completedUnitCount = completed
    }

    /// The transfers in flight.
    var activeTransferIds: [String] {
        lock.withLock { Array(progresses.keys) }
    }

    /// Runs work as a new transfer: its id and Progress, registered until work returns.
    private func start(_ work: @escaping (String, Progress) async -> Void) -> Progress {
        let transferId = UUID().uuidString
        let progress = begin(transferId)
        let task = Task {
            defer { self.end(transferId) }
            await work(transferId, progress)
        }
        // still waiting for the app: the wait ends at once; sent: the app answers the call with Cancelled
        progress.cancellationHandler = { [backend, logger] in
            logger.info("transfer \(transferId, privacy: .public) cancelled")
            task.cancel()
            Task {
                await backend.sendIfConnected { $0.cancelTransfer(transferId) }
            }
        }
        return progress
    }

    private func begin(_ transferId: String) -> Progress {
        let progress = Progress(totalUnitCount: 0)
        lock.withLock {
            progresses[transferId] = progress
        }
        return progress
    }

    private func end(_ transferId: String) {
        lock.withLock {
            _ = progresses.removeValue(forKey: transferId)
        }
    }

    /// A new, empty regular file in the temporary directory, open for writing.
    private func makeFile(named name: String) throws -> (URL, FileHandle) {
        let file = try temporaryDirectory().appendingPathComponent(name, isDirectory: false)
        guard FileManager.default.createFile(atPath: file.path, contents: nil) else {
            throw CocoaError(.fileWriteUnknown, userInfo: [NSFilePathErrorKey: file.path])
        }
        do {
            return (file, try FileHandle(forWritingTo: file))
        } catch {
            try? FileManager.default.removeItem(at: file)
            throw error
        }
    }
}
