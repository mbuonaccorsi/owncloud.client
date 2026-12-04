// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import os

/// Enumerates a container (or the working set) by asking the app.
///
/// Stateless: page tokens and sync anchors are the app's opaque data, and the
/// container identifier crosses as its raw value.
final class Enumerator: NSObject, NSFileProviderEnumerator {
    /// The change batch size when the system suggests none.
    static let defaultBatchSize = 200

    let container: NSFileProviderItemIdentifier
    private let backend: BackendConnection
    private let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "FileProviderExt", category: "enumerator")

    init(container: NSFileProviderItemIdentifier, backend: BackendConnection) {
        self.container = container
        self.backend = backend
        super.init()
    }

    func invalidate() {}

    func enumerateItems(for observer: NSFileProviderEnumerationObserver, startingAt page: NSFileProviderPage) {
        let pageData = Self.isInitial(page) ? nil : page.rawValue
        let container = container
        Task {
            do {
                let (dictionaries, nextPage): ([[AnyHashable: Any]], Data?) = try await backend.withBackend { proxy, finish in
                    proxy.enumerateItems(inContainer: container.rawValue, page: pageData) { items, nextPage, error in
                        if let error {
                            finish(.failure(error))
                        } else {
                            finish(.success((items ?? [], nextPage)))
                        }
                    }
                }
                let items = self.items(from: dictionaries)
                if !items.isEmpty {
                    observer.didEnumerate(items)
                }
                observer.finishEnumerating(upTo: nextPage.map { NSFileProviderPage($0) })
            } catch {
                observer.finishEnumeratingWithError(ErrorMapping.fileProviderError(error, itemIdentifier: container))
            }
        }
    }

    func enumerateChanges(for observer: NSFileProviderChangeObserver, from anchor: NSFileProviderSyncAnchor) {
        let container = container
        let suggested = observer.suggestedBatchSize ?? 0
        let limit = suggested > 0 ? suggested : Self.defaultBatchSize
        Task {
            do {
                let (updated, deleted, newAnchor, moreComing): ([[AnyHashable: Any]], [String], Data?, Bool) = try await backend.withBackend { proxy, finish in
                    proxy.enumerateChanges(inContainer: container.rawValue, fromAnchor: anchor.rawValue, limit: limit) { updated, deleted, newAnchor, moreComing, error in
                        if let error {
                            finish(.failure(error))
                        } else {
                            finish(.success((updated ?? [], deleted ?? [], newAnchor, moreComing)))
                        }
                    }
                }
                guard let newAnchor else {
                    logger.fault("the app sent changes without a new anchor")
                    throw ErrorMapping.fileProviderError(code: .cannotSynchronize)
                }
                let items = self.items(from: updated)
                if !items.isEmpty {
                    observer.didUpdate(items)
                }
                if !deleted.isEmpty {
                    observer.didDeleteItems(withIdentifiers: deleted.map { NSFileProviderItemIdentifier($0) })
                }
                observer.finishEnumeratingChanges(upTo: NSFileProviderSyncAnchor(newAnchor), moreComing: moreComing)
            } catch {
                observer.finishEnumeratingWithError(ErrorMapping.fileProviderError(error, itemIdentifier: container))
            }
        }
    }

    func currentSyncAnchor(completionHandler: @escaping (NSFileProviderSyncAnchor?) -> Void) {
        let container = container
        Task {
            do {
                let anchor: Data? = try await backend.withBackend { proxy, finish in
                    proxy.currentSyncAnchor(forContainer: container.rawValue) { anchor, error in
                        if let error {
                            finish(.failure(error))
                        } else {
                            finish(.success(anchor))
                        }
                    }
                }
                completionHandler(anchor.map { NSFileProviderSyncAnchor($0) })
            } catch {
                logger.error("no sync anchor: \(error.localizedDescription, privacy: .public)")
                completionHandler(nil)
            }
        }
    }

    /// The system's initial pages mean "from the start"; the app's first page is nil.
    static func isInitial(_ page: NSFileProviderPage) -> Bool {
        page.rawValue == NSFileProviderPage.initialPageSortedByName as Data || page.rawValue == NSFileProviderPage.initialPageSortedByDate as Data
    }

    private func items(from dictionaries: [[AnyHashable: Any]]) -> [NSFileProviderItem] {
        dictionaries.compactMap { dictionary in
            guard let item = Item(dictionary: dictionary) else {
                logger.fault("dropped an item the app sent without identifier, parent or name")
                return nil
            }
            return item
        }
    }
}

/// A container that is always empty (the trash: deletions are never trashed).
final class EmptyEnumerator: NSObject, NSFileProviderEnumerator {
    static let anchor = NSFileProviderSyncAnchor(Data("empty".utf8))

    func invalidate() {}

    func enumerateItems(for observer: NSFileProviderEnumerationObserver, startingAt page: NSFileProviderPage) {
        observer.finishEnumerating(upTo: nil)
    }

    func enumerateChanges(for observer: NSFileProviderChangeObserver, from anchor: NSFileProviderSyncAnchor) {
        observer.finishEnumeratingChanges(upTo: Self.anchor, moreComing: false)
    }

    func currentSyncAnchor(completionHandler: @escaping (NSFileProviderSyncAnchor?) -> Void) {
        completionHandler(Self.anchor)
    }
}
