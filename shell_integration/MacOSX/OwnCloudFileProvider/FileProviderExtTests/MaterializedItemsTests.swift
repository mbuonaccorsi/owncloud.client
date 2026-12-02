// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

/// The system's enumerator of materialised items, scripted: pages of identifiers, optionally failing.
final class FakeMaterializedEnumerator: NSObject, NSFileProviderEnumerator, @unchecked Sendable {
    let pages: [[String]]
    /// The page whose enumeration fails, if any.
    let failingPage: Int?
    /// Hands out the first page again instead of the next.
    let repeatsItself: Bool

    private let lock = NSLock()
    private var _invalidated = false
    private var _requestedPages: [Int] = []

    var invalidated: Bool { lock.withLock { _invalidated } }
    var requestedPages: [Int] { lock.withLock { _requestedPages } }

    init(pages: [[String]], failingPage: Int? = nil, repeatsItself: Bool = false) {
        self.pages = pages
        self.failingPage = failingPage
        self.repeatsItself = repeatsItself
    }

    /// count identifiers m0, m1, ... in pages of pageSize.
    convenience init(count: Int, pageSize: Int = 100) {
        let identifiers = (0 ..< count).map { "m\($0)" }
        self.init(pages: stride(from: 0, to: count, by: pageSize).map { Array(identifiers[$0 ..< min($0 + pageSize, count)]) })
    }

    func invalidate() {
        lock.withLock { _invalidated = true }
    }

    func enumerateItems(for observer: NSFileProviderEnumerationObserver, startingAt page: NSFileProviderPage) {
        let index = page.rawValue == NSFileProviderPage.initialPageSortedByName as Data ? 0 : Int(String(decoding: page.rawValue, as: UTF8.self)) ?? -1
        lock.withLock { _requestedPages.append(index) }
        // as the system does: later, on another queue
        DispatchQueue.global().async { [self] in
            if index == failingPage || index < 0 {
                observer.finishEnumeratingWithError(NSFileProviderError(.serverUnreachable))
                return
            }
            let identifiers = index < pages.count ? pages[index] : []
            if !identifiers.isEmpty {
                observer.didEnumerate(identifiers.compactMap { Item(dictionary: MockBackend.file($0)) })
            }
            let next = repeatsItself ? 0 : index + 1
            observer.finishEnumerating(upTo: next < pages.count ? NSFileProviderPage(Data("\(next)".utf8)) : nil)
        }
    }
}

final class MaterializedItemsTests: XCTestCase {
    /// Runs one update; true when its completion was called.
    private func update(_ items: MaterializedItems, timeout: TimeInterval = 3) async -> Bool {
        let done = expectation(description: "update completed")
        items.update { done.fulfill() }
        return await XCTWaiter().fulfillment(of: [done], timeout: timeout) == .completed
    }

    private func batches(_ backend: MockBackend) -> [String] {
        backend.materializedBatches.map { "\($0.identifiers.count)\($0.isLast ? "/last" : "")" }
    }

    func testBatchesOf500() {
        func shape(_ count: Int) -> [String] {
            MaterializedItems.batches(of: (0 ..< count).map { "i\($0)" }).map { "\($0.identifiers.count)\($0.isLast ? "/last" : "")" }
        }
        XCTAssertEqual(MaterializedItems.batchSize, 500)
        XCTAssertEqual(shape(0), ["0/last"], "an empty set is sent, so that the app clears its own")
        XCTAssertEqual(shape(1), ["1/last"])
        XCTAssertEqual(shape(500), ["500/last"])
        XCTAssertEqual(shape(501), ["500", "1/last"])
        XCTAssertEqual(shape(1000), ["500", "500/last"])
        XCTAssertEqual(shape(1001), ["500", "500", "1/last"])

        let identifiers = (0 ..< 1001).map { "i\($0)" }
        XCTAssertEqual(MaterializedItems.batches(of: identifiers).flatMap(\.identifiers), identifiers, "every identifier once, in order")
    }

    func testTheWholeSetIsSentInBatchesWithTheLastOneFlagged() async throws {
        for (count, expected) in [(0, ["0/last"]), (1, ["1/last"]), (500, ["500/last"]), (501, ["500", "1/last"]), (1200, ["500", "500", "200/last"])] {
            let backend = MockBackend()
            let (connection, _, _, _) = await makeConnectedBackend(backend)
            let enumerator = FakeMaterializedEnumerator(count: count, pageSize: 300)
            let items = MaterializedItems(backend: connection, enumerator: { enumerator })

            let completed = await update(items)

            XCTAssertTrue(completed, "\(count) items: completed")
            XCTAssertEqual(batches(backend), expected, "\(count) items")
            XCTAssertEqual(backend.materializedBatches.flatMap(\.identifiers), (0 ..< count).map { "m\($0)" }, "\(count) items: each once, in order")
            XCTAssertTrue(enumerator.invalidated, "\(count) items: the enumerator is invalidated")
            XCTAssertEqual(enumerator.requestedPages, Array(0 ..< max(1, (count + 299) / 300)), "\(count) items: every page read once")
        }
    }

    func testASetThatCannotBeReadIsNotSent() async throws {
        let backend = MockBackend()
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let failing = FakeMaterializedEnumerator(count: 1200, pageSize: 300)
        let midway = FakeMaterializedEnumerator(pages: failing.pages, failingPage: 2)
        let readMidway = await update(MaterializedItems(backend: connection, enumerator: { midway }))
        XCTAssertTrue(readMidway)
        XCTAssertEqual(backend.materializedBatches.count, 0, "two pages read, the third failed: nothing sent, the app keeps its set")
        XCTAssertTrue(midway.invalidated)

        let noEnumerator = await update(MaterializedItems(backend: connection, enumerator: { throw NSFileProviderError(.providerDomainNotFound) }))
        XCTAssertTrue(noEnumerator)
        XCTAssertEqual(backend.materializedBatches.count, 0, "no enumerator: nothing sent")

        let looping = FakeMaterializedEnumerator(pages: [["a"], ["b"]], repeatsItself: true)
        let loop = await update(MaterializedItems(backend: connection, enumerator: { looping }))
        XCTAssertTrue(loop)
        XCTAssertEqual(backend.materializedBatches.count, 0, "an enumerator repeating its first page: given up")
        XCTAssertLessThanOrEqual(looping.requestedPages.count, 3)
    }

    func testWithoutTheAppTheUpdateStillCompletes() async throws {
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: bell.ring, terminate: { XCTFail("terminated: \($0)") })
        let items = MaterializedItems(backend: connection, enumerator: { FakeMaterializedEnumerator(count: 3) })

        let completed = await update(items)
        XCTAssertTrue(completed)
        XCTAssertGreaterThan(bell.rings, 0)
    }

    func testUpdatesRunOneAtATime() async throws {
        let backend = MockBackend()
        // every batch is answered a little later, so that two updates would interleave if they could
        backend.materializedItemsChanged = { _, _, reply in
            DispatchQueue.global().asyncAfter(deadline: .now() + 0.02) { reply() }
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let first = FakeMaterializedEnumerator(count: 1001, pageSize: 1001)
        let second = FakeMaterializedEnumerator(pages: [["x"]])
        var enumerators = [first, second]
        let lock = NSLock()
        let items = MaterializedItems(backend: connection, enumerator: { lock.withLock { enumerators.removeFirst() } })

        let done = expectation(description: "both updates completed")
        done.expectedFulfillmentCount = 2
        nonisolated(unsafe) var order: [Int] = []
        items.update { lock.withLock { order.append(1) }; done.fulfill() }
        items.update { lock.withLock { order.append(2) }; done.fulfill() }
        await fulfillment(of: [done], timeout: 5)

        XCTAssertEqual(batches(backend), ["500", "500", "1/last", "1/last"], "the second set after the whole first one")
        XCTAssertEqual(backend.materializedBatches.last?.identifiers, ["x"])
        XCTAssertEqual(order, [1, 2])
    }

    func testTheExtensionSendsTheSetWhenTheSystemSaysItChanged() async throws {
        let backend = MockBackend()
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let directory = try makeTemporaryDirectory(self)
        let enumerator = FakeMaterializedEnumerator(count: 501)
        let ext = FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                        configuration: makeConfiguration(), backend: connection, temporaryDirectory: { directory },
                                        terminate: { _ in XCTFail("terminated") }, materializedEnumerator: { enumerator })

        let done = expectation(description: "materializedItemsDidChange completed")
        ext.materializedItemsDidChange { done.fulfill() }
        await fulfillment(of: [done], timeout: 3)

        XCTAssertEqual(batches(backend), ["500", "1/last"])
        XCTAssertEqual(backend.calls, ["hello", "materializedItemsChanged", "materializedItemsChanged"])
    }
}
