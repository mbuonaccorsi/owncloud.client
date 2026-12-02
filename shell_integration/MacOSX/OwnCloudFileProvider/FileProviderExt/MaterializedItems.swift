// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import os

/// Tells the app which items the system holds the contents of (materializedItemsDidChange, and every
/// new connection from the app: see FileProviderExtension).
///
/// The whole set is read from the system's enumerator of materialised items first, then sent in
/// batches of batchSize identifiers, the last one with isLastBatch: the app replaces its set with the
/// batches it received up to the last one. Every batch of an update goes to the same connection: when
/// it is lost or replaced part-way, the update stops (the app drops a set it got only part of when its
/// connection changes, and the new connection gets the whole set from its own update). A set that cannot
/// be read completely is not sent at all, so the app's set stays as it was; an empty set is one empty
/// last batch.
///
/// Updates run one at a time. Requests while one runs are merged into a single update after it, which
/// reads the set then; each request's completion runs when the update that covered it is done.
final class MaterializedItems: @unchecked Sendable {
    static let batchSize = 500

    private let backend: BackendConnection
    private let enumerator: () throws -> NSFileProviderEnumerator
    /// For tests: runs after each batch the app acknowledged (its index), before the next one is sent.
    private let afterBatch: (@Sendable (Int) async -> Void)?
    private let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "FileProviderExt", category: "materialized")

    private let lock = NSLock()
    /// The update running or queued last.
    private var last: Task<Void, Never>?
    /// The completions of the queued update that hasn't started yet; nil when none is queued.
    private var queued: [() -> Void]?

    /// enumerator: a new enumerator of the materialised items (NSFileProviderManager.enumeratorForMaterializedItems()).
    /// afterBatch: nil in production (see the property).
    init(backend: BackendConnection, enumerator: @escaping () throws -> NSFileProviderEnumerator,
         afterBatch: (@Sendable (Int) async -> Void)? = nil) {
        self.backend = backend
        self.enumerator = enumerator
        self.afterBatch = afterBatch
    }

    /// Reads the set and sends it, after any update still running; then calls completionHandler.
    func update(completionHandler: @escaping () -> Void) {
        lock.withLock {
            if queued != nil {
                // the queued update hasn't read the set yet: it covers this request too
                queued?.append(completionHandler)
                return
            }
            queued = [completionHandler]
            let previous = last
            last = Task { [self] in
                await previous?.value
                let completions: [() -> Void] = lock.withLock {
                    defer { queued = nil }
                    return queued ?? []
                }
                await send()
                completions.forEach { $0() }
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
            let link = try await backend.greetedLink()
            for (index, batch) in batches.enumerated() {
                if index > 0 {
                    await afterBatch?(index - 1)
                }
                try await backend.withBackend(on: link) { (proxy, finish: @escaping (Result<Void, Error>) -> Void) in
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
