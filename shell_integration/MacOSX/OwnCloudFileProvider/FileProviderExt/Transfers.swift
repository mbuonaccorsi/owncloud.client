// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import os

/// Transfers between the app and the extension's files: the app reads or writes
/// a FileHandle the extension opened; the extension owns the file and its
/// Progress, which the app drives through transferProgress.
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
        let transferId = UUID().uuidString
        let progress = begin(transferId)
        // a non-empty content version, else the current one
        let contentVersion = requestedVersion.flatMap { $0.contentVersion.isEmpty ? nil : $0.contentVersion }

        let task = Task {
            defer { self.end(transferId) }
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
