// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

/// Edges of the enumerator and of the download that the per-type tests leave out.
final class ReadPathGapTests: XCTestCase {
    private func enumerate(_ backend: MockBackend, page: NSFileProviderPage = NSFileProviderPage(NSFileProviderPage.initialPageSortedByName as Data))
        async -> EnumerationObserver {
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let observer = EnumerationObserver(self)
        Enumerator(container: .rootContainer, backend: connection).enumerateItems(for: observer, startingAt: page)
        await fulfillment(of: [observer.finished], timeout: 2)
        return observer
    }

    // MARK: Enumerator

    func testAPageOfNoItemsWithANextPageContinues() async throws {
        let next = Data("uuid|3|next".utf8)
        let backend = MockBackend()
        backend.enumerateItems = { _, _, reply in reply([], next, nil) }

        let observer = await enumerate(backend)

        XCTAssertNil(observer.error)
        XCTAssertTrue(observer.items.isEmpty)
        XCTAssertEqual(observer.nextPage??.rawValue, next, "an empty page is not the last page")
    }

    func testAPageOfOnlyUnusableItemsWithANextPageContinues() async throws {
        let next = Data("n".utf8)
        let backend = MockBackend()
        backend.enumerateItems = { _, _, reply in reply([["id": "no parent or name"]], next, nil) }

        let observer = await enumerate(backend)

        XCTAssertNil(observer.error)
        XCTAssertTrue(observer.items.isEmpty)
        XCTAssertEqual(observer.nextPage??.rawValue, next)
    }

    func testNoItemsAndNoNextPageIsAnEmptyContainer() async throws {
        let backend = MockBackend()
        backend.enumerateItems = { _, _, reply in reply(nil, nil, nil) }

        let observer = await enumerate(backend)

        XCTAssertNil(observer.error)
        XCTAssertTrue(observer.items.isEmpty)
        XCTAssertNil(observer.nextPage ?? nil)
        if case .none = observer.nextPage {
            XCTFail("the enumeration must finish")
        }
    }

    func testAnExpiredPageIsPageExpired() async throws {
        let backend = MockBackend()
        backend.enumerateItems = { _, _, reply in reply(nil, nil, MockBackend.error(.pageExpired)) }

        let observer = await enumerate(backend, page: NSFileProviderPage(Data("stale".utf8)))

        assertError(observer.error, NSFileProviderErrorDomain, NSFileProviderError.Code.pageExpired.rawValue)
    }

    func testNoAnchorAndNoErrorIsNoAnchor() async throws {
        let backend = MockBackend()
        backend.currentSyncAnchor = { _, reply in reply(nil, nil) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let replied = expectation(description: "anchor")
        var anchor: NSFileProviderSyncAnchor? = NSFileProviderSyncAnchor(Data("not called".utf8))
        Enumerator(container: .rootContainer, backend: connection).currentSyncAnchor {
            anchor = $0
            replied.fulfill()
        }
        await fulfillment(of: [replied], timeout: 2)

        XCTAssertNil(anchor)
    }

    func testNoAnchorWithoutTheAppIsNoAnchorAndStillCompletes() async throws {
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: bell.ring, terminate: { _ in })

        let replied = expectation(description: "anchor")
        var anchor: NSFileProviderSyncAnchor? = NSFileProviderSyncAnchor(Data("not called".utf8))
        Enumerator(container: .workingSet, backend: connection).currentSyncAnchor {
            anchor = $0
            replied.fulfill()
        }
        await fulfillment(of: [replied], timeout: 3)

        XCTAssertNil(anchor)
        XCTAssertGreaterThan(bell.rings, 0, "the extension asked the app to dial in")
    }

    func testAnExpiredAnchorOfTheAnchorCallIsNil() async throws {
        let backend = MockBackend()
        backend.currentSyncAnchor = { _, reply in reply(nil, MockBackend.error(.notAuthenticated)) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let replied = expectation(description: "anchor")
        var anchor: NSFileProviderSyncAnchor? = NSFileProviderSyncAnchor(Data("not called".utf8))
        Enumerator(container: .rootContainer, backend: connection).currentSyncAnchor {
            anchor = $0
            replied.fulfill()
        }
        await fulfillment(of: [replied], timeout: 2)

        XCTAssertNil(anchor)
    }

    // MARK: Transfers

    func testDownloadsGetDistinctFilesInsideTheTemporaryDirectory() async throws {
        let directory = try makeTemporaryDirectory(self)
        let backend = MockBackend()
        backend.fetchContents = { identifier, _, handle, _, reply in
            try? handle.write(contentsOf: Data("bytes of \(identifier)".utf8))
            reply(MockBackend.file(identifier), nil)
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let transfers = Transfers(backend: connection, temporaryDirectory: { directory })

        let first = DownloadResult(self)
        let second = DownloadResult(self)
        _ = transfers.download(NSFileProviderItemIdentifier("one"), version: nil, completionHandler: first.complete)
        _ = transfers.download(NSFileProviderItemIdentifier("two"), version: nil, completionHandler: second.complete)
        await fulfillment(of: [first.done, second.done], timeout: 2)

        let urls = try [XCTUnwrap(first.url), XCTUnwrap(second.url)]
        XCTAssertNotEqual(urls[0], urls[1])
        for url in urls {
            XCTAssertEqual(url.deletingLastPathComponent().standardizedFileURL, directory.standardizedFileURL)
        }
        XCTAssertEqual(try Data(contentsOf: urls[0]), Data("bytes of one".utf8))
        XCTAssertEqual(try Data(contentsOf: urls[1]), Data("bytes of two".utf8))
        XCTAssertTrue(transfers.activeTransferIds.isEmpty, "finished transfers are forgotten")
    }

    func testBytesWrittenThroughADupedDescriptorLandInTheFile() async throws {
        // the contract: the app works on a dup() of the descriptor the extension opened, and the
        // extension still owns (and closes) its own
        let directory = try makeTemporaryDirectory(self)
        let payload = Data((0 ..< 300_000).map { UInt8(truncatingIfNeeded: $0 &* 7) })
        let backend = MockBackend()
        backend.fetchContents = { identifier, _, handle, _, reply in
            let duplicate = dup(handle.fileDescriptor)
            let appSide = FileHandle(fileDescriptor: duplicate, closeOnDealloc: true)
            DispatchQueue.global().async {
                var offset = 0
                while offset < payload.count {
                    let end = min(offset + 65536, payload.count)
                    try? appSide.write(contentsOf: payload[offset ..< end])
                    offset = end
                }
                try? appSide.close()
                reply(MockBackend.file(identifier, size: Int64(payload.count)), nil)
            }
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let transfers = Transfers(backend: connection, temporaryDirectory: { directory })

        let result = DownloadResult(self)
        _ = transfers.download(NSFileProviderItemIdentifier("big"), version: nil, completionHandler: result.complete)
        await fulfillment(of: [result.done], timeout: 5)

        XCTAssertNil(result.error)
        XCTAssertEqual(try Data(contentsOf: try XCTUnwrap(result.url)), payload)
        XCTAssertEqual(result.item?.documentSize??.int64Value, Int64(payload.count))
    }

    func testAFailedDownloadLeavesNothingBehind() async throws {
        let directory = try makeTemporaryDirectory(self)
        let backend = MockBackend()
        backend.fetchContents = { _, _, handle, _, reply in
            try? handle.write(contentsOf: Data("partial".utf8))
            reply(nil, MockBackend.error(.noSuchItem))
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let transfers = Transfers(backend: connection, temporaryDirectory: { directory })

        let result = DownloadResult(self)
        _ = transfers.download(NSFileProviderItemIdentifier("gone"), version: nil, completionHandler: result.complete)
        await fulfillment(of: [result.done], timeout: 2)

        XCTAssertNil(result.url)
        XCTAssertEqual(try FileManager.default.contentsOfDirectory(atPath: directory.path), [])
        let item = result.error?.nsError.userInfo[NSFileProviderErrorNonExistentItemIdentifierKey] as? String
        XCTAssertEqual(item, "gone", "the error names the item")
    }
}
