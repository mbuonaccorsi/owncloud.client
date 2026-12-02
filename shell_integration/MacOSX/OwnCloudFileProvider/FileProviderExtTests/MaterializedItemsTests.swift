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

/// Replies a backend holds back until the test releases them.
final class HeldReplies: @unchecked Sendable {
    private let lock = NSLock()
    private var replies: [() -> Void] = []
    private var passThrough = false

    func hold(_ reply: @escaping () -> Void) {
        let now: Bool = lock.withLock {
            if !passThrough {
                replies.append(reply)
            }
            return passThrough
        }
        if now {
            reply()
        }
    }

    /// Sends the held replies; with andFromNowOn later ones go out at once.
    func releaseAll(andFromNowOn: Bool) {
        let held: [() -> Void] = lock.withLock {
            passThrough = andFromNowOn
            defer { replies.removeAll() }
            return replies
        }
        held.forEach { $0() }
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

    func testUpdatesRunOneAtATimeAndThoseWaitingAreMerged() async throws {
        let backend = MockBackend()
        let replies = HeldReplies()
        backend.materializedItemsChanged = { _, _, reply in replies.hold(reply) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let lock = NSLock()
        var enumerators = [FakeMaterializedEnumerator(count: 1001, pageSize: 1001), FakeMaterializedEnumerator(pages: [["x"]])]
        var reads = 0
        let items = MaterializedItems(backend: connection, enumerator: {
            lock.withLock {
                reads += 1
                return enumerators.removeFirst()
            }
        })

        let done = expectation(description: "every update completed")
        done.expectedFulfillmentCount = 3
        nonisolated(unsafe) var order: [Int] = []
        items.update { lock.withLock { order.append(1) }; done.fulfill() }
        let firstBatchSent = await waitUntil { backend.materializedBatches.count == 1 }
        XCTAssertTrue(firstBatchSent)
        // while the first one is under way: one update for both
        items.update { lock.withLock { order.append(2) }; done.fulfill() }
        items.update { lock.withLock { order.append(3) }; done.fulfill() }
        replies.releaseAll(andFromNowOn: true)
        await fulfillment(of: [done], timeout: 5)

        XCTAssertEqual(batches(backend), ["500", "500", "1/last", "1/last"], "the second set after the whole first one, once")
        XCTAssertEqual(backend.materializedBatches.last?.identifiers, ["x"])
        XCTAssertEqual(lock.withLock { reads }, 2, "the merged update read the set once")
        XCTAssertEqual(order, [1, 2, 3])
    }

    func testAnUpdateStopsWhenTheConnectionChanges() async throws {
        let first = MockBackend()
        let replies = HeldReplies()
        first.materializedItemsChanged = { _, _, reply in replies.hold(reply) }
        let (connection, _, _, _) = await makeConnectedBackend(first)
        let items = MaterializedItems(backend: connection, enumerator: { FakeMaterializedEnumerator(count: 501) })

        let done = expectation(description: "update completed")
        items.update { done.fulfill() }
        let firstBatchSent = await waitUntil { first.materializedBatches.count == 1 }
        XCTAssertTrue(firstBatchSent)
        // a new connection from the app replaces the one the update is sending on
        let second = MockBackend()
        await connection.attach(BackendLink(channel: MockChannel(backend: second)))
        let replaced = await waitUntil { second.helloCount == 1 }
        XCTAssertTrue(replaced)
        await fulfillment(of: [done], timeout: 3)
        replies.releaseAll(andFromNowOn: true)
        try await Task.sleep(for: .milliseconds(100))

        XCTAssertEqual(batches(first), ["500"], "the old connection got the first batch only")
        XCTAssertEqual(second.materializedBatches.count, 0, "the rest never goes to the new connection: it would take the tail for the whole set")
    }

    func testAConnectionReplacedBetweenTwoBatchesGetsNothingOfTheUpdate() async throws {
        // batch 1 is acknowledged by the old connection; then the app connects anew, before batch 2
        let first = MockBackend()
        let (connection, _, _, _) = await makeConnectedBackend(first)
        let second = MockBackend()
        let items = MaterializedItems(backend: connection, enumerator: { FakeMaterializedEnumerator(count: 501) }, afterBatch: { index in
            guard index == 0 else {
                return
            }
            await connection.attach(BackendLink(channel: MockChannel(backend: second)))
            _ = await waitUntil { await connection.isConnected && second.helloCount == 1 }
        })

        let done = expectation(description: "update completed")
        items.update { done.fulfill() }
        await fulfillment(of: [done], timeout: 3)

        XCTAssertEqual(second.helloCount, 1, "the new connection was greeted between the batches")
        XCTAssertEqual(batches(first), ["500"], "the old connection acknowledged the first batch")
        XCTAssertEqual(second.materializedBatches.count, 0, "the rest of the update must not reach the new connection: it would take the tail for the whole set")
    }

    func testACallPinnedToAReplacedConnectionNeverReachesTheNewOne() async throws {
        // what keeps an update's batches on one connection (the window between two batches can't be forced here)
        let first = MockBackend()
        let (connection, _, _, _) = await makeConnectedBackend(first)
        let link = try await connection.greetedLink()
        let pinned: Void? = try? await connection.withBackend(on: link) { (proxy, finish: @escaping (Result<Void, Error>) -> Void) in
            proxy.materializedItemsChanged(["a"], isLastBatch: false) { finish(.success(())) }
        }
        XCTAssertNotNil(pinned, "the greeted connection takes the call")

        let second = MockBackend()
        await connection.attach(BackendLink(channel: MockChannel(backend: second)))
        let replaced = await waitUntil { second.helloCount == 1 }
        XCTAssertTrue(replaced)
        do {
            try await connection.withBackend(on: link) { (proxy, finish: @escaping (Result<Void, Error>) -> Void) in
                proxy.materializedItemsChanged(["b"], isLastBatch: true) { finish(.success(())) }
            }
            XCTFail("a call pinned to the replaced connection must fail")
        } catch {
            assertServerUnreachable(error)
        }
        XCTAssertEqual(batches(first), ["1"])
        XCTAssertEqual(second.materializedBatches.count, 0)
        XCTAssertFalse(second.calls.contains("materializedItemsChanged"))
    }

    func testTheExtensionSendsTheWholeSetToEveryNewConnection() async throws {
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: bell.ring, terminate: { XCTFail("terminated: \($0)") })
        let directory = try makeTemporaryDirectory(self)
        let lock = NSLock()
        var count = 501
        let ext = FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                        configuration: makeConfiguration(), backend: connection, temporaryDirectory: { directory },
                                        terminate: { _ in XCTFail("terminated") },
                                        materializedEnumerator: { FakeMaterializedEnumerator(count: lock.withLock { count }) })

        // a change while the app is away: the update gives up after the wait
        let failed = expectation(description: "the update without the app completed")
        ext.materializedItemsDidChange { failed.fulfill() }
        await fulfillment(of: [failed], timeout: 3)

        // the app connects: it gets the whole set, the change included
        let first = MockBackend()
        await connection.attach(BackendLink(channel: MockChannel(backend: first)))
        let sentToFirst = await waitUntil { first.materializedBatches.last?.isLast == true }
        XCTAssertTrue(sentToFirst)
        XCTAssertEqual(batches(first), ["500", "1/last"])
        XCTAssertEqual(first.calls, ["hello", "materializedItemsChanged", "materializedItemsChanged"])

        // a later connection (the app restarted) gets it again, as it is then
        lock.withLock { count = 2 }
        let second = MockBackend()
        await connection.attach(BackendLink(channel: MockChannel(backend: second)))
        let sentToSecond = await waitUntil { second.materializedBatches.last?.isLast == true }
        XCTAssertTrue(sentToSecond)
        XCTAssertEqual(batches(second), ["2/last"])
        XCTAssertEqual(batches(first), ["500", "1/last"], "nothing more to the old connection")
    }

    func testAConnectionChangeMidUpdateEndsWithTheWholeSetOnTheNewConnection() async throws {
        let first = MockBackend()
        let replies = HeldReplies()
        first.materializedItemsChanged = { _, _, reply in replies.hold(reply) }
        let (connection, _, _, _) = await makeConnectedBackend(first)
        let directory = try makeTemporaryDirectory(self)
        let ext = FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                        configuration: makeConfiguration(), backend: connection, temporaryDirectory: { directory },
                                        terminate: { _ in XCTFail("terminated") }, materializedEnumerator: { FakeMaterializedEnumerator(count: 501) })

        let done = expectation(description: "materializedItemsDidChange completed")
        ext.materializedItemsDidChange { done.fulfill() }
        let firstBatchSent = await waitUntil { first.materializedBatches.count == 1 }
        XCTAssertTrue(firstBatchSent)
        let second = MockBackend()
        await connection.attach(BackendLink(channel: MockChannel(backend: second)))
        await fulfillment(of: [done], timeout: 3)
        let sentToSecond = await waitUntil { second.materializedBatches.last?.isLast == true }
        replies.releaseAll(andFromNowOn: true)

        XCTAssertTrue(sentToSecond)
        XCTAssertEqual(batches(first), ["500"])
        XCTAssertEqual(batches(second), ["500", "1/last"], "the new connection has the whole set")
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
