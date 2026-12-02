// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import os

/// Tells the app which items the system holds the contents of (materializedItemsDidChange).
///
/// The whole set is read from the system's enumerator of materialised items first, then sent in
/// batches of batchSize identifiers, the last one with isLastBatch: the app replaces its set with the
/// batches it received up to the last one. A set that cannot be read completely is not sent at all,
/// so the app's set stays as it was; an empty set is one empty last batch. Updates run one at a time:
/// a change while one is sent is read and sent after it.
final class MaterializedItems: @unchecked Sendable {
    static let batchSize = 500

    private let backend: BackendConnection
    private let enumerator: () throws -> NSFileProviderEnumerator
    private let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "FileProviderExt", category: "materialized")

    private let lock = NSLock()
    private var last: Task<Void, Never>?

    /// enumerator: a new enumerator of the materialised items (NSFileProviderManager.enumeratorForMaterializedItems()).
    init(backend: BackendConnection, enumerator: @escaping () throws -> NSFileProviderEnumerator) {
        self.backend = backend
        self.enumerator = enumerator
    }

    /// Reads the set and sends it, after any update still running; then calls completionHandler.
    func update(completionHandler: @escaping () -> Void) {
        lock.withLock {
            let previous = last
            last = Task { [self] in
                await previous?.value
                await send()
                completionHandler()
            }
        }
    }

    /// The identifiers in batches of size, the last one flagged; one empty last batch for none.
    static func batches(of identifiers: [String], size: Int = batchSize) -> [(identifiers: [String], isLast: Bool)] {
        guard !identifiers.isEmpty else {
            return [([], true)]
        }
        let starts = Array(stride(from: 0, to: identifiers.count, by: size))
        return starts.map { start in
            let end = min(start + size, identifiers.count)
            return (Array(identifiers[start ..< end]), end == identifiers.count)
        }
    }

    /// Every item identifier an enumerator lists, page by page.
    static func identifiers(of enumerator: NSFileProviderEnumerator) async throws -> [String] {
        var identifiers: [String] = []
        var page = NSFileProviderPage(NSFileProviderPage.initialPageSortedByName as Data)
        while true {
            let (items, next) = try await withCheckedThrowingContinuation { continuation in
                enumerator.enumerateItems(for: PageObserver(continuation), startingAt: page)
            }
            identifiers += items
            guard let next else {
                return identifiers
            }
            // an enumerator handing out the same page again would never end
            guard next != page else {
                throw ErrorMapping.fileProviderError(code: .pageExpired)
            }
            page = next
        }
    }

    private func send() async {
        let identifiers: [String]
        do {
            let materialized = try enumerator()
            defer { materialized.invalidate() }
            identifiers = try await Self.identifiers(of: materialized)
        } catch {
            logger.error("cannot read the materialised items, the app keeps the set it has: \(error.localizedDescription, privacy: .public)")
            return
        }
        let batches = Self.batches(of: identifiers)
        do {
            for batch in batches {
                try await backend.withBackend { (proxy, finish: @escaping (Result<Void, Error>) -> Void) in
                    proxy.materializedItemsChanged(batch.identifiers, isLastBatch: batch.isLast) {
                        finish(.success(()))
                    }
                }
            }
            logger.info("sent \(identifiers.count) materialised item(s) in \(batches.count) batch(es)")
        } catch {
            logger.error("cannot send the materialised items: \(error.localizedDescription, privacy: .public)")
        }
    }
}

/// Collects one page of an enumeration; resumes once.
private final class PageObserver: NSObject, NSFileProviderEnumerationObserver, @unchecked Sendable {
    private let lock = NSLock()
    private var continuation: CheckedContinuation<([String], NSFileProviderPage?), Error>?
    private var identifiers: [String] = []

    init(_ continuation: CheckedContinuation<([String], NSFileProviderPage?), Error>) {
        self.continuation = continuation
    }

    func didEnumerate(_ updatedItems: [NSFileProviderItemProtocol]) {
        lock.withLock {
            identifiers += updatedItems.map(\.itemIdentifier.rawValue)
        }
    }

    func finishEnumerating(upTo nextPage: NSFileProviderPage?) {
        let (continuation, identifiers) = take()
        continuation?.resume(returning: (identifiers, nextPage))
    }

    func finishEnumeratingWithError(_ error: Error) {
        let (continuation, _) = take()
        continuation?.resume(throwing: error)
    }

    private func take() -> (CheckedContinuation<([String], NSFileProviderPage?), Error>?, [String]) {
        lock.withLock {
            defer { continuation = nil }
            return (continuation, identifiers)
        }
    }
}
