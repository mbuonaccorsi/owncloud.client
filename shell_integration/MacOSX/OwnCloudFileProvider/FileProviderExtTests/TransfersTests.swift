// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

/// The outcome of one fetchContents.
final class DownloadResult: @unchecked Sendable {
    let done: XCTestExpectation
    private(set) var url: URL?
    private(set) var item: NSFileProviderItem?
    private(set) var error: Error?

    init(_ testCase: XCTestCase) {
        done = testCase.expectation(description: "download completed")
    }

    func complete(_ url: URL?, _ item: NSFileProviderItem?, _ error: Error?) {
        self.url = url
        self.item = item
        self.error = error
        done.fulfill()
    }
}

final class TransfersTests: XCTestCase {
    private func makeTransfers(_ backend: MockBackend, directory: URL) async -> (Transfers, BackendConnection) {
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        return (Transfers(backend: connection, temporaryDirectory: { directory }), connection)
    }

    private func contents(of directory: URL) -> [String] {
        (try? FileManager.default.contentsOfDirectory(atPath: directory.path)) ?? []
    }

    func testDownloadWritesIntoATemporaryRegularFileAndClosesIt() async throws {
        let directory = try makeTemporaryDirectory(self)
        let backend = MockBackend()
        var request: (String, Data?, String)?
        var destination: FileHandle?
        var isRegularFile = false
        backend.fetchContents = { identifier, version, handle, transferId, reply in
            request = (identifier, version, transferId)
            destination = handle
            var info = stat()
            isRegularFile = fstat(handle.fileDescriptor, &info) == 0 && (info.st_mode & S_IFMT) == S_IFREG
            try? handle.write(contentsOf: Data("hello, world".utf8))
            reply(MockBackend.file(identifier, size: 12), nil)
        }
        let (transfers, _) = await makeTransfers(backend, directory: directory)

        let result = DownloadResult(self)
        let progress = transfers.download(NSFileProviderItemIdentifier("file-1"), version: nil, completionHandler: result.complete)
        await fulfillment(of: [result.done], timeout: 2)

        XCTAssertNil(result.error)
        let url = try XCTUnwrap(result.url)
        XCTAssertEqual(url.deletingLastPathComponent().standardizedFileURL, directory.standardizedFileURL, "in the temporary directory")
        XCTAssertEqual(try Data(contentsOf: url), Data("hello, world".utf8))
        XCTAssertEqual(result.item?.itemIdentifier.rawValue, "file-1")
        XCTAssertEqual(result.item?.documentSize??.int64Value, 12)
        XCTAssertEqual(request?.0, "file-1")
        XCTAssertNil(request?.1, "no version: the current one")
        XCTAssertFalse(request?.2.isEmpty ?? true)
        XCTAssertTrue(isRegularFile, "only regular files are passed")
        XCTAssertThrowsError(try destination?.write(contentsOf: Data("late".utf8)), "closed before completing")
        XCTAssertFalse(progress.isCancelled)
        XCTAssertTrue(transfers.activeTransferIds.isEmpty)
    }

    func testRequestedVersionPassesItsContentVersion() async throws {
        let directory = try makeTemporaryDirectory(self)
        let backend = MockBackend()
        var versions: [Data?] = []
        backend.fetchContents = { identifier, version, _, _, reply in
            versions.append(version)
            reply(MockBackend.file(identifier), nil)
        }
        let (transfers, _) = await makeTransfers(backend, directory: directory)

        let wanted = DownloadResult(self)
        _ = transfers.download(NSFileProviderItemIdentifier("f"),
                               version: NSFileProviderItemVersion(contentVersion: Data("SHA1:1".utf8), metadataVersion: Data("m".utf8)),
                               completionHandler: wanted.complete)
        let empty = DownloadResult(self)
        _ = transfers.download(NSFileProviderItemIdentifier("f"),
                               version: NSFileProviderItemVersion(contentVersion: Data(), metadataVersion: Data()),
                               completionHandler: empty.complete)
        await fulfillment(of: [wanted.done, empty.done], timeout: 2)

        XCTAssertEqual(Set(versions.map { $0 ?? Data("nil".utf8) }), Set([Data("SHA1:1".utf8), Data("nil".utf8)]))
    }

    func testFailedDownloadRemovesTheFileAndMapsTheError() async throws {
        let directory = try makeTemporaryDirectory(self)
        let backend = MockBackend()
        backend.fetchContents = { _, _, handle, _, reply in
            try? handle.write(contentsOf: Data("partial".utf8))
            reply(nil, MockBackend.error(.noSuchItem, "deleted on the server"))
        }
        let (transfers, _) = await makeTransfers(backend, directory: directory)

        let result = DownloadResult(self)
        _ = transfers.download(NSFileProviderItemIdentifier("gone"), version: nil, completionHandler: result.complete)
        await fulfillment(of: [result.done], timeout: 2)

        assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.noSuchItem.rawValue)
        XCTAssertEqual(result.error?.nsError.userInfo[NSFileProviderErrorNonExistentItemIdentifierKey] as? String, "gone")
        XCTAssertNil(result.url)
        XCTAssertNil(result.item)
        XCTAssertEqual(contents(of: directory), [], "the partial file is removed")
    }

    func testAnUnusableItemFailsTheDownload() async throws {
        let directory = try makeTemporaryDirectory(self)
        let backend = MockBackend()
        backend.fetchContents = { _, _, _, _, reply in reply(["id": "x"], nil) }
        let (transfers, _) = await makeTransfers(backend, directory: directory)

        let result = DownloadResult(self)
        _ = transfers.download(NSFileProviderItemIdentifier("x"), version: nil, completionHandler: result.complete)
        await fulfillment(of: [result.done], timeout: 2)

        assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)
        XCTAssertEqual(contents(of: directory), [])
    }

    func testNoTemporaryDirectoryFailsTheDownload() async throws {
        let backend = MockBackend()
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let transfers = Transfers(backend: connection, temporaryDirectory: { throw CocoaError(.fileNoSuchFile) })

        let result = DownloadResult(self)
        _ = transfers.download(NSFileProviderItemIdentifier("x"), version: nil, completionHandler: result.complete)
        await fulfillment(of: [result.done], timeout: 2)

        assertError(result.error, NSCocoaErrorDomain, CocoaError.Code.fileNoSuchFile.rawValue)
        XCTAssertFalse(backend.calls.contains("fetchContents"))
    }

    func testProgressFollowsTheApp() async throws {
        let directory = try makeTemporaryDirectory(self)
        let backend = MockBackend()
        let reply = HeldReply<Void>()
        var transferId: String?
        backend.fetchContents = { identifier, _, _, id, send in
            transferId = id
            reply.hold { send(MockBackend.file(identifier), nil) }
        }
        let (transfers, _) = await makeTransfers(backend, directory: directory)

        let result = DownloadResult(self)
        let progress = transfers.download(NSFileProviderItemIdentifier("big"), version: nil, completionHandler: result.complete)
        let started = await waitUntil { reply.isHeld }
        XCTAssertTrue(started)
        let id = try XCTUnwrap(transferId)
        XCTAssertEqual(transfers.activeTransferIds, [id])

        transfers.updateProgress(transferId: id, completed: 250, total: 1000)
        XCTAssertEqual(progress.totalUnitCount, 1000)
        XCTAssertEqual(progress.completedUnitCount, 250)
        transfers.updateProgress(transferId: "someone else's", completed: 999, total: 1000)
        XCTAssertEqual(progress.completedUnitCount, 250)

        reply.release(())
        await fulfillment(of: [result.done], timeout: 2)
        XCTAssertNil(result.error)
        XCTAssertTrue(transfers.activeTransferIds.isEmpty)
        // after the end, the app's late progress is ignored
        transfers.updateProgress(transferId: id, completed: 1, total: 1000)
        XCTAssertEqual(progress.completedUnitCount, 250)
    }

    func testCancellingTheProgressCancelsTheTransfer() async throws {
        let directory = try makeTemporaryDirectory(self)
        let backend = MockBackend()
        let reply = HeldReply<Error>()
        var transferId: String?
        backend.fetchContents = { _, _, _, id, send in
            transferId = id
            reply.hold { send(nil, $0) }
        }
        let (transfers, _) = await makeTransfers(backend, directory: directory)

        let result = DownloadResult(self)
        let progress = transfers.download(NSFileProviderItemIdentifier("big"), version: nil, completionHandler: result.complete)
        _ = await waitUntil { reply.isHeld }

        progress.cancel()
        let cancelled = await waitUntil { !backend.cancelledTransfers.isEmpty }
        XCTAssertTrue(cancelled)
        XCTAssertEqual(backend.cancelledTransfers, [try XCTUnwrap(transferId)])

        // the app answers the pending call with Cancelled
        reply.release(MockBackend.error(.cancelled, "cancelled"))
        await fulfillment(of: [result.done], timeout: 2)
        assertError(result.error, NSCocoaErrorDomain, CocoaError.Code.userCancelled.rawValue)
        XCTAssertEqual(contents(of: directory), [])
    }

    func testCancellingBeforeTheAppConnectsNeverStartsTheTransfer() async throws {
        let directory = try makeTemporaryDirectory(self)
        let backend = MockBackend()
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), ring: bell.ring, terminate: { _ in })
        let transfers = Transfers(backend: connection, temporaryDirectory: { directory })

        let result = DownloadResult(self)
        let progress = transfers.download(NSFileProviderItemIdentifier("x"), version: nil, completionHandler: result.complete)
        _ = await waitUntil { bell.rings >= 1 }
        let start = Date()
        progress.cancel()
        // no connection ever arrives: the wait ends by itself, long before the 5 s timeout
        await fulfillment(of: [result.done], timeout: 2)

        XCTAssertLessThan(Date().timeIntervalSince(start), 1.0, "completes promptly")
        assertError(result.error, NSCocoaErrorDomain, CocoaError.Code.userCancelled.rawValue)
        XCTAssertEqual(contents(of: directory), [])
        XCTAssertTrue(transfers.activeTransferIds.isEmpty)
        try await Task.sleep(for: .milliseconds(100))
        let rings = bell.rings
        try await Task.sleep(for: .milliseconds(200))
        XCTAssertEqual(bell.rings, rings, "the bell stops: nobody else waits")

        // a connection arriving later never sees the transfer
        await connection.attach(BackendLink(channel: MockChannel(backend: backend)))
        _ = await waitUntil { await connection.isConnected }
        XCTAssertEqual(backend.calls, ["hello"])
    }

    func testLosingTheConnectionMidDownloadFailsWithServerUnreachable() async throws {
        let directory = try makeTemporaryDirectory(self)
        let backend = MockBackend()
        let reply = HeldReply<Void>()
        backend.fetchContents = { identifier, _, _, _, send in reply.hold { send(MockBackend.file(identifier), nil) } }
        let (connection, link, _, _) = await makeConnectedBackend(backend)
        let transfers = Transfers(backend: connection, temporaryDirectory: { directory })

        let result = DownloadResult(self)
        _ = transfers.download(NSFileProviderItemIdentifier("x"), version: nil, completionHandler: result.complete)
        _ = await waitUntil { reply.isHeld }
        link.fail(BackendConnection.unreachable("test"))
        await connection.detach(link)
        await fulfillment(of: [result.done], timeout: 2)

        assertServerUnreachable(result.error)
        XCTAssertEqual(contents(of: directory), [])
    }
}
