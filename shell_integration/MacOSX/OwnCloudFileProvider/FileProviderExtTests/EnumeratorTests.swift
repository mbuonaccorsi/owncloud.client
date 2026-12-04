// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

/// Records one enumerateItems call.
final class EnumerationObserver: NSObject, NSFileProviderEnumerationObserver {
    let finished: XCTestExpectation
    private(set) var items: [NSFileProviderItem] = []
    private(set) var nextPage: NSFileProviderPage??
    private(set) var error: Error?

    init(_ testCase: XCTestCase) {
        finished = testCase.expectation(description: "enumeration finished")
    }

    func didEnumerate(_ updatedItems: [NSFileProviderItem]) {
        items += updatedItems
    }

    func finishEnumerating(upTo nextPage: NSFileProviderPage?) {
        self.nextPage = .some(nextPage)
        finished.fulfill()
    }

    func finishEnumeratingWithError(_ error: Error) {
        self.error = error
        finished.fulfill()
    }
}

/// Records one enumerateChanges call; suggests no batch size.
class ChangeObserver: NSObject, NSFileProviderChangeObserver {
    let finished: XCTestExpectation
    private(set) var updated: [NSFileProviderItem] = []
    private(set) var deleted: [NSFileProviderItemIdentifier] = []
    private(set) var anchor: NSFileProviderSyncAnchor?
    private(set) var moreComing: Bool?
    private(set) var error: Error?
    /// The order of the observer calls.
    private(set) var events: [String] = []

    init(_ testCase: XCTestCase) {
        finished = testCase.expectation(description: "change enumeration finished")
    }

    func didUpdate(_ updatedItems: [NSFileProviderItem]) {
        events.append("update")
        updated += updatedItems
    }

    func didDeleteItems(withIdentifiers deletedItemIdentifiers: [NSFileProviderItemIdentifier]) {
        events.append("delete")
        deleted += deletedItemIdentifiers
    }

    func finishEnumeratingChanges(upTo anchor: NSFileProviderSyncAnchor, moreComing: Bool) {
        events.append("finish")
        self.anchor = anchor
        self.moreComing = moreComing
        finished.fulfill()
    }

    func finishEnumeratingWithError(_ error: Error) {
        events.append("error")
        self.error = error
        finished.fulfill()
    }
}

final class BatchSizeChangeObserver: ChangeObserver {
    @objc var suggestedBatchSize: Int { 17 }
}

final class EnumeratorTests: XCTestCase {
    private func identifiers(_ items: [NSFileProviderItem]) -> [String] {
        items.map(\.itemIdentifier.rawValue)
    }

    // MARK: Items

    func testPagesAreOpaqueAndTheContainerCrossesAsItsRawValue() async throws {
        let backend = MockBackend()
        let pageTwo = Data("uuid|7|b".utf8)
        var requests: [(String, Data?)] = []
        backend.enumerateItems = { container, page, reply in
            requests.append((container, page))
            if page == nil {
                reply([MockBackend.file("a"), MockBackend.file("b")], pageTwo, nil)
            } else {
                reply([MockBackend.file("c")], nil, nil)
            }
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let enumerator = Enumerator(container: .rootContainer, backend: connection)

        let first = EnumerationObserver(self)
        enumerator.enumerateItems(for: first, startingAt: NSFileProviderPage(NSFileProviderPage.initialPageSortedByName as Data))
        await fulfillment(of: [first.finished], timeout: 2)
        XCTAssertNil(first.error)
        XCTAssertEqual(identifiers(first.items), ["a", "b"])
        XCTAssertEqual(first.nextPage??.rawValue, pageTwo)

        let second = EnumerationObserver(self)
        enumerator.enumerateItems(for: second, startingAt: try XCTUnwrap(first.nextPage ?? nil))
        await fulfillment(of: [second.finished], timeout: 2)
        XCTAssertEqual(identifiers(second.items), ["c"])
        if case .none = second.nextPage {
            XCTFail("not finished")
        }
        XCTAssertNil(second.nextPage ?? nil, "no page after the last one")

        XCTAssertEqual(requests.map(\.0), [OCFPRootContainerId, OCFPRootContainerId])
        XCTAssertNil(requests[0].1, "the system's initial page is the app's nil page")
        XCTAssertEqual(requests[1].1, pageTwo)
    }

    func testInitialPageSortedByDateIsAlsoTheFirstPage() async throws {
        let backend = MockBackend()
        var pages: [Data?] = []
        backend.enumerateItems = { _, page, reply in
            pages.append(page)
            reply([], nil, nil)
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let observer = EnumerationObserver(self)
        Enumerator(container: .workingSet, backend: connection)
            .enumerateItems(for: observer, startingAt: NSFileProviderPage(NSFileProviderPage.initialPageSortedByDate as Data))
        await fulfillment(of: [observer.finished], timeout: 2)

        XCTAssertEqual(pages.count, 1)
        XCTAssertNil(pages[0] ?? nil)
        XCTAssertTrue(observer.items.isEmpty)
    }

    func testWorkingSetAndFoldersAreEnumeratedByRawValue() async throws {
        let backend = MockBackend()
        var containers: [String] = []
        backend.enumerateItems = { container, _, reply in
            containers.append(container)
            reply([], nil, nil)
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        for container in [NSFileProviderItemIdentifier.workingSet, NSFileProviderItemIdentifier("00000042ocfolder")] {
            let observer = EnumerationObserver(self)
            Enumerator(container: container, backend: connection)
                .enumerateItems(for: observer, startingAt: NSFileProviderPage(NSFileProviderPage.initialPageSortedByName as Data))
            await fulfillment(of: [observer.finished], timeout: 2)
        }
        XCTAssertEqual(containers, [OCFPWorkingSetContainerId, "00000042ocfolder"])
    }

    func testItemEnumerationErrorsAreMapped() async throws {
        let backend = MockBackend()
        backend.enumerateItems = { _, _, reply in reply(nil, nil, MockBackend.error(.pageExpired)) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let observer = EnumerationObserver(self)
        Enumerator(container: NSFileProviderItemIdentifier("folder"), backend: connection)
            .enumerateItems(for: observer, startingAt: NSFileProviderPage(Data("stale".utf8)))
        await fulfillment(of: [observer.finished], timeout: 2)

        assertError(observer.error, NSFileProviderErrorDomain, NSFileProviderError.Code.pageExpired.rawValue)
        XCTAssertTrue(observer.items.isEmpty)
    }

    func testUnusableItemsAreDropped() async throws {
        let backend = MockBackend()
        backend.enumerateItems = { _, _, reply in reply([MockBackend.file("good"), ["id": "bad"]], nil, nil) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let observer = EnumerationObserver(self)
        Enumerator(container: .rootContainer, backend: connection)
            .enumerateItems(for: observer, startingAt: NSFileProviderPage(NSFileProviderPage.initialPageSortedByName as Data))
        await fulfillment(of: [observer.finished], timeout: 2)

        XCTAssertEqual(identifiers(observer.items), ["good"])
    }

    func testEnumerationWithoutTheAppFailsWithServerUnreachable() async throws {
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: Bell().ring, terminate: { _ in })

        let observer = EnumerationObserver(self)
        Enumerator(container: .rootContainer, backend: connection)
            .enumerateItems(for: observer, startingAt: NSFileProviderPage(NSFileProviderPage.initialPageSortedByName as Data))
        await fulfillment(of: [observer.finished], timeout: 3)

        assertServerUnreachable(observer.error)
    }

    // MARK: Changes

    func testChangeBatch() async throws {
        let backend = MockBackend()
        var request: (String, Data, Int)?
        backend.enumerateChanges = { container, anchor, limit, reply in
            request = (container, anchor, limit)
            reply([MockBackend.file("moved", parent: "elsewhere"), MockBackend.file("edited")], ["gone1", "gone2"], Data("anchor-2".utf8), true, nil)
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let observer = ChangeObserver(self)
        Enumerator(container: .workingSet, backend: connection)
            .enumerateChanges(for: observer, from: NSFileProviderSyncAnchor(Data("anchor-1".utf8)))
        await fulfillment(of: [observer.finished], timeout: 2)

        XCTAssertNil(observer.error)
        XCTAssertEqual(request?.0, OCFPWorkingSetContainerId)
        XCTAssertEqual(request?.1, Data("anchor-1".utf8))
        XCTAssertEqual(request?.2, Enumerator.defaultBatchSize, "the default without a suggestion")
        XCTAssertEqual(identifiers(observer.updated), ["moved", "edited"])
        XCTAssertEqual(observer.updated.first?.parentItemIdentifier.rawValue, "elsewhere", "a move is one update")
        XCTAssertEqual(observer.deleted.map(\.rawValue), ["gone1", "gone2"])
        XCTAssertEqual(observer.anchor?.rawValue, Data("anchor-2".utf8))
        XCTAssertEqual(observer.moreComing, true)
        XCTAssertEqual(observer.events, ["update", "delete", "finish"])
    }

    func testLastChangeBatchAndEmptyBatch() async throws {
        let backend = MockBackend()
        backend.enumerateChanges = { _, _, _, reply in reply([], [], Data("same".utf8), false, nil) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let observer = ChangeObserver(self)
        Enumerator(container: .workingSet, backend: connection)
            .enumerateChanges(for: observer, from: NSFileProviderSyncAnchor(Data("same".utf8)))
        await fulfillment(of: [observer.finished], timeout: 2)

        XCTAssertEqual(observer.moreComing, false)
        XCTAssertEqual(observer.anchor?.rawValue, Data("same".utf8))
        XCTAssertEqual(observer.events, ["finish"], "nothing to report: no empty update or delete calls")
    }

    func testSuggestedBatchSizeIsTheLimit() async throws {
        let backend = MockBackend()
        var limit: Int?
        backend.enumerateChanges = { _, anchor, requested, reply in
            limit = requested
            reply([], [], anchor, false, nil)
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let observer = BatchSizeChangeObserver(self)
        Enumerator(container: .workingSet, backend: connection)
            .enumerateChanges(for: observer, from: NSFileProviderSyncAnchor(Data("a".utf8)))
        await fulfillment(of: [observer.finished], timeout: 2)

        XCTAssertEqual(limit, 17)
    }

    func testExpiredAnchor() async throws {
        let backend = MockBackend()
        backend.enumerateChanges = { _, _, _, reply in reply(nil, nil, nil, false, MockBackend.error(.syncAnchorExpired)) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let observer = ChangeObserver(self)
        Enumerator(container: NSFileProviderItemIdentifier("folder"), backend: connection)
            .enumerateChanges(for: observer, from: NSFileProviderSyncAnchor(Data("foreign".utf8)))
        await fulfillment(of: [observer.finished], timeout: 2)

        assertError(observer.error, NSFileProviderErrorDomain, NSFileProviderError.Code.syncAnchorExpired.rawValue)
        XCTAssertEqual(observer.events, ["error"])
    }

    func testChangesWithoutANewAnchorCannotSynchronize() async throws {
        let backend = MockBackend()
        backend.enumerateChanges = { _, _, _, reply in reply([MockBackend.file("x")], [], nil, false, nil) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let observer = ChangeObserver(self)
        Enumerator(container: .workingSet, backend: connection)
            .enumerateChanges(for: observer, from: NSFileProviderSyncAnchor(Data("a".utf8)))
        await fulfillment(of: [observer.finished], timeout: 2)

        assertError(observer.error, NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)
        XCTAssertEqual(observer.events, ["error"], "no partial batch")
    }

    // MARK: Anchor

    func testCurrentSyncAnchor() async throws {
        let backend = MockBackend()
        var container: String?
        backend.currentSyncAnchor = { requested, reply in
            container = requested
            reply(Data("uuid|42".utf8), nil)
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let replied = expectation(description: "anchor")
        var anchor: NSFileProviderSyncAnchor?
        Enumerator(container: .workingSet, backend: connection).currentSyncAnchor {
            anchor = $0
            replied.fulfill()
        }
        await fulfillment(of: [replied], timeout: 2)

        XCTAssertEqual(container, OCFPWorkingSetContainerId)
        XCTAssertEqual(anchor?.rawValue, Data("uuid|42".utf8))
    }

    func testCurrentSyncAnchorIsNilOnError() async throws {
        let backend = MockBackend()
        backend.currentSyncAnchor = { _, reply in reply(nil, MockBackend.error(.serverUnreachable)) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let replied = expectation(description: "anchor")
        var anchor: NSFileProviderSyncAnchor? = NSFileProviderSyncAnchor(Data("not called".utf8))
        Enumerator(container: .workingSet, backend: connection).currentSyncAnchor {
            anchor = $0
            replied.fulfill()
        }
        await fulfillment(of: [replied], timeout: 2)

        XCTAssertNil(anchor)
    }

    // MARK: Trash

    func testEmptyEnumerator() async throws {
        let enumerator = EmptyEnumerator()

        let items = EnumerationObserver(self)
        enumerator.enumerateItems(for: items, startingAt: NSFileProviderPage(NSFileProviderPage.initialPageSortedByName as Data))
        let changes = ChangeObserver(self)
        enumerator.enumerateChanges(for: changes, from: NSFileProviderSyncAnchor(Data("x".utf8)))
        let replied = expectation(description: "anchor")
        var anchor: NSFileProviderSyncAnchor?
        enumerator.currentSyncAnchor {
            anchor = $0
            replied.fulfill()
        }
        await fulfillment(of: [items.finished, changes.finished, replied], timeout: 1)

        XCTAssertTrue(items.items.isEmpty)
        XCTAssertNil(items.error)
        XCTAssertNil(items.nextPage ?? nil)
        XCTAssertEqual(changes.events, ["finish"])
        XCTAssertEqual(changes.moreComing, false)
        XCTAssertNotNil(anchor)
        XCTAssertEqual(changes.anchor, anchor)
    }
}
