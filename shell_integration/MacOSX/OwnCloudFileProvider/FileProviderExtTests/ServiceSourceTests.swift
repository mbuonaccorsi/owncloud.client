// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

/// The extension behind its real listener, and an "app" connection dialled in to
/// it the way the client's host does (exporting a mock backend, pinging first).
final class ServiceSourceTests: XCTestCase {
    private var extensionUnderTest: FileProviderExtension!
    private var connection: BackendConnection!
    private var bell: Bell!
    private var backend: MockBackend!
    private var appConnection: NSXPCConnection?
    private var terminations: [String] = []
    private let lock = NSLock()
    /// The exits after a refused hello (BackendConnection's terminate).
    private var helloExits: Terminations!

    override func setUp() async throws {
        bell = Bell()
        backend = MockBackend()
        helloExits = Terminations()
        connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: bell.ring, terminate: helloExits.terminate)
        let directory = try makeTemporaryDirectory(self)
        extensionUnderTest = FileProviderExtension(
            domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
            configuration: makeConfiguration(),
            backend: connection,
            temporaryDirectory: { directory },
            terminate: { [weak self] reason in
                guard let self else { return }
                lock.withLock { self.terminations.append(reason) }
            })
    }

    override func tearDown() async throws {
        appConnection?.invalidate()
        extensionUnderTest.invalidate()
        extensionUnderTest = nil
    }

    private var serviceSource: NSFileProviderServiceSource {
        get throws {
            var sources: [NSFileProviderServiceSource]?
            _ = extensionUnderTest.supportedServiceSources(for: .rootContainer) { result, _ in sources = result }
            return try XCTUnwrap(sources?.first)
        }
    }

    /// Dials in like MacFileProviderHost: backend exported, extension interface remote.
    /// lost: fulfilled when the app's side sees the connection interrupted or invalidated.
    private func dial(lost: XCTestExpectation? = nil) throws -> NSXPCConnection {
        let endpoint = try serviceSource.makeListenerEndpoint()
        let app = NSXPCConnection(listenerEndpoint: endpoint)
        app.exportedInterface = OCFPBackendInterface()
        app.exportedObject = backend
        app.remoteObjectInterface = OCFPExtensionInterface()
        lost?.assertForOverFulfill = false
        // as MacFileProviderHost, either ends the connection
        app.interruptionHandler = { lost?.fulfill() }
        app.invalidationHandler = { lost?.fulfill() }
        app.resume()
        appConnection = app
        return app
    }

    private func extensionProxy(_ app: NSXPCConnection) -> OCFPExtensionProtocol {
        app.remoteObjectProxyWithErrorHandler { error in
            XCTFail("message to the extension failed: \(error)")
        } as! OCFPExtensionProtocol
    }

    private func ping(_ app: NSXPCConnection) async {
        let pong = expectation(description: "ping replied")
        sendPing(app, pong)
        await fulfillment(of: [pong], timeout: 2)
    }

    /// Not async: an XPC proxy's async variant could wait forever.
    private func sendPing(_ app: NSXPCConnection, _ pong: XCTestExpectation) {
        extensionProxy(app).ping { pong.fulfill() }
    }

    private func item(_ identifier: String) async -> (NSFileProviderItem?, Error?) {
        await withCheckedContinuation { continuation in
            _ = extensionUnderTest.item(for: NSFileProviderItemIdentifier(identifier), request: NSFileProviderRequest()) { item, error in
                continuation.resume(returning: (item, error))
            }
        }
    }

    // MARK: The service

    func testOneSourceNamedAfterTheExtensionForEveryItem() throws {
        var forRoot: [NSFileProviderServiceSource]?
        var forItem: [NSFileProviderServiceSource]?
        _ = extensionUnderTest.supportedServiceSources(for: .rootContainer) { sources, _ in forRoot = sources }
        _ = extensionUnderTest.supportedServiceSources(for: NSFileProviderItemIdentifier("deep/item")) { sources, _ in forItem = sources }

        XCTAssertEqual(forRoot?.count, 1)
        XCTAssertEqual(forRoot?.first?.serviceName.rawValue, "com.example.client.FileProviderExt.backend")
        XCTAssertEqual(forRoot?.first?.serviceName.rawValue, OCFPServiceName("com.example.client.FileProviderExt"))
        XCTAssertTrue(forRoot?.first === forItem?.first, "the same source, so the same listener")
    }

    func testPeerRequirement() throws {
        let source = ServiceSource(configuration: makeConfiguration(team: "ABCDE12345"), backend: connection,
                                   transfers: Transfers(backend: connection, temporaryDirectory: { URL(fileURLWithPath: "/nonexistent") }),
                                   terminate: { _ in })
        XCTAssertEqual(source.peerRequirement,
                       "anchor apple generic and identifier \"com.example.client\" and certificate leaf[subject.OU] = \"ABCDE12345\"")

        let adHoc = ServiceSource(configuration: makeConfiguration(team: ""), backend: connection,
                                  transfers: Transfers(backend: connection, temporaryDirectory: { URL(fileURLWithPath: "/nonexistent") }),
                                  terminate: { _ in })
        XCTAssertNil(adHoc.peerRequirement, "ad hoc: no check")
    }

    func testTheServiceIsRestricted() throws {
        // only reachable through NSFileProviderManager getServiceWithName:, by processes that can manage the domain
        let source = try serviceSource
        // through the protocol's optional requirement, as the system asks
        XCTAssertEqual(source.isRestricted, true)
    }

    // MARK: Over XPC

    func testPingNeedsNoHello() async throws {
        // the app never answers hello
        let helloReply = HeldReply<Void>()
        backend.hello = { _, _, reply in helloReply.hold { reply(true, myProtocolVersion, "1.0", nil) } }
        let app = try dial()
        await ping(app)

        let connected = await connection.isConnected
        XCTAssertFalse(connected, "the ping is answered without a hello reply")
        let greeted = await waitUntil { helloReply.isHeld }
        XCTAssertTrue(greeted, "the accepted connection is greeted at once")

        helloReply.release(())
        let promoted = await waitUntil { await self.connection.isConnected }
        XCTAssertTrue(promoted, "and used once the app replied")
        XCTAssertEqual(backend.calls, ["hello"])
        XCTAssertEqual(bell.rings, 0)
    }

    func testRequestsReachTheAppAfterOneHello() async throws {
        let app = try dial()
        await ping(app)

        let (first, firstError) = await item("one")
        let (second, _) = await item("two")

        XCTAssertNil(firstError)
        XCTAssertEqual(first?.itemIdentifier.rawValue, "one")
        XCTAssertEqual(first?.itemVersion?.contentVersion, Data("c-one".utf8), "NSData survives the wire")
        XCTAssertEqual(second?.itemIdentifier.rawValue, "two")
        XCTAssertEqual(backend.calls, ["hello", "item", "item"])
        XCTAssertEqual(backend.helloArguments.first?.1, testDomainIdentifier)
    }

    func testARequestBeforeTheAppDialsRingsAndResumesOnTheConnection() async throws {
        let pending = Task { await self.item("early") }
        let rang = await waitUntil { self.bell.rings >= 1 }
        XCTAssertTrue(rang)

        let app = try dial()
        await ping(app)
        let (item, error) = await pending.value

        XCTAssertNil(error)
        XCTAssertEqual(item?.itemIdentifier.rawValue, "early")
    }

    func testCollectionsCrossTheWire() async throws {
        backend.enumerateItems = { _, _, reply in
            reply([MockBackend.file("a"), MockBackend.file("b")], Data("next".utf8), nil)
        }
        backend.enumerateChanges = { _, _, _, reply in
            reply([MockBackend.file("c")], ["d", "e"], Data("anchor-2".utf8), true, nil)
        }
        let app = try dial()
        await ping(app)

        let enumerator = try extensionUnderTest.enumerator(for: .rootContainer, request: NSFileProviderRequest())
        let items = EnumerationObserver(self)
        enumerator.enumerateItems(for: items, startingAt: NSFileProviderPage(NSFileProviderPage.initialPageSortedByName as Data))
        let changes = ChangeObserver(self)
        enumerator.enumerateChanges?(for: changes, from: NSFileProviderSyncAnchor(Data("anchor-1".utf8)))
        await fulfillment(of: [items.finished, changes.finished], timeout: 2)

        XCTAssertNil(items.error)
        XCTAssertEqual(items.items.map(\.itemIdentifier.rawValue), ["a", "b"])
        XCTAssertEqual(items.nextPage??.rawValue, Data("next".utf8))
        XCTAssertNil(changes.error)
        XCTAssertEqual(changes.updated.map(\.itemIdentifier.rawValue), ["c"])
        XCTAssertEqual(changes.deleted.map(\.rawValue), ["d", "e"])
        XCTAssertEqual(changes.moreComing, true)
    }

    func testBackendErrorsCrossTheWireWithTheirItem() async throws {
        backend.item = { _, reply in
            reply(nil, MockBackend.error(.filenameCollision, "clash", item: MockBackend.file("other")))
        }
        let app = try dial()
        await ping(app)

        let (_, error) = await item("x")

        assertError(error, NSFileProviderErrorDomain, NSFileProviderError.Code.filenameCollision.rawValue)
        XCTAssertEqual((error?.nsError.userInfo[NSFileProviderErrorItemKey] as? NSFileProviderItem)?.itemIdentifier.rawValue, "other")
    }

    func testDownloadThroughAFileHandleWithProgress() async throws {
        let progressSent = HeldReply<Void>()
        var app: NSXPCConnection!
        backend.fetchContents = { identifier, _, handle, transferId, reply in
            try? handle.write(contentsOf: Data("bytes over xpc".utf8))
            // the app reports progress, then replies; one connection keeps the order
            (app.remoteObjectProxy as! OCFPExtensionProtocol).transferProgress(forTransferId: transferId, completed: 14, total: 14)
            progressSent.hold { reply(MockBackend.file(identifier, size: 14), nil) }
        }
        app = try dial()
        await ping(app)

        let result = DownloadResult(self)
        let progress = extensionUnderTest.fetchContents(for: NSFileProviderItemIdentifier("doc"), version: nil, request: NSFileProviderRequest(),
                                                        completionHandler: result.complete)
        let sent = await waitUntil { progressSent.isHeld }
        XCTAssertTrue(sent)
        await ping(app) // the progress message was handled before this reply
        XCTAssertEqual(progress.completedUnitCount, 14)
        XCTAssertEqual(progress.totalUnitCount, 14)
        progressSent.release(())
        await fulfillment(of: [result.done], timeout: 2)

        XCTAssertNil(result.error)
        XCTAssertEqual(try Data(contentsOf: try XCTUnwrap(result.url)), Data("bytes over xpc".utf8))
        XCTAssertEqual(result.item?.documentSize??.int64Value, 14)
    }

    func testCancellingADownloadReachesTheApp() async throws {
        let reply = HeldReply<Error>()
        backend.fetchContents = { _, _, _, _, send in reply.hold { send(nil, $0) } }
        let app = try dial()
        await ping(app)

        let result = DownloadResult(self)
        let progress = extensionUnderTest.fetchContents(for: NSFileProviderItemIdentifier("doc"), version: nil, request: NSFileProviderRequest(),
                                                        completionHandler: result.complete)
        _ = await waitUntil { reply.isHeld }
        progress.cancel()
        let cancelled = await waitUntil { !self.backend.cancelledTransfers.isEmpty }
        XCTAssertTrue(cancelled)
        reply.release(MockBackend.error(.cancelled))
        await fulfillment(of: [result.done], timeout: 2)

        assertError(result.error, NSCocoaErrorDomain, CocoaError.Code.userCancelled.rawValue)
    }

    func testTerminateIsHandedOn() async throws {
        let app = try dial()
        await ping(app)

        extensionProxy(app).terminate(withReason: "protocol version 2 required")
        await ping(app)

        XCTAssertEqual(lock.withLock { terminations }, ["protocol version 2 required"])
    }

    func testTheAppGoingAwayFailsCallsInFlightAndRingsForANewConnection() async throws {
        let reply = HeldReply<Void>()
        backend.item = { identifier, send in reply.hold { send(MockBackend.file(identifier), nil) } }
        let app = try dial()
        await ping(app)

        let pending = Task { await self.item("x") }
        _ = await waitUntil { reply.isHeld }
        app.invalidate()
        let (item, error) = await pending.value

        XCTAssertNil(item)
        assertServerUnreachable(error)
        let disconnected = await waitUntil { await !self.connection.isConnected }
        XCTAssertTrue(disconnected)

        // the next request rings for a new connection
        let rings = bell.rings
        let later = Task { await self.item("y") }
        let rang = await waitUntil { self.bell.rings > rings }
        XCTAssertTrue(rang)
        reply.release(()) // a late reply on the old connection goes nowhere
        backend.item = { identifier, send in send(MockBackend.file(identifier), nil) }
        let redial = try dial()
        await ping(redial)
        let (laterItem, laterError) = await later.value
        XCTAssertNil(laterError)
        XCTAssertEqual(laterItem?.itemIdentifier.rawValue, "y")
        XCTAssertEqual(backend.helloCount, 2)
    }

    func testARefusedHelloClosesTheConnection() async throws {
        backend.hello = { _, _, reply in reply(false, myProtocolVersion + 1, "9.9", nil) }
        let closed = expectation(description: "the app's side lost the connection")
        let app = try dial(lost: closed)
        await ping(app)

        let (_, error) = await item("x")

        assertServerUnreachable(error)
        await fulfillment(of: [closed], timeout: 2)
        XCTAssertEqual(backend.calls, ["hello"])
        XCTAssertEqual(helloExits.reasons.count, 1, "another protocol version: the extension exits")
        XCTAssertEqual(lock.withLock { terminations }, [], "on its own, not because the app asked")
    }

    func testAnOlderAppRefusingStaysUpAndFailsRequestsAtOnce() async throws {
        backend.hello = { _, _, reply in reply(false, myProtocolVersion - 1, "0.9", nil) }
        let closed = expectation(description: "the app's side lost the connection")
        let app = try dial(lost: closed)
        await ping(app)

        let (_, waited) = await item("x")
        await fulfillment(of: [closed], timeout: 2)
        let start = Date()
        let (_, error) = await item("y")

        assertServerUnreachable(waited)
        assertServerUnreachable(error)
        XCTAssertLessThan(Date().timeIntervalSince(start), 0.25, "at once, no wait for a connection")
        XCTAssertEqual(helloExits.reasons, [], "the extension stays up")
        XCTAssertEqual(backend.calls, ["hello"])
    }

    func testAHelloRefusedWithAnErrorDoesNotExit() async throws {
        backend.hello = { _, _, reply in reply(false, myProtocolVersion, nil, MockBackend.error(.unsupported, "another domain")) }
        let closed = expectation(description: "the app's side lost the connection")
        let app = try dial(lost: closed)
        await ping(app)

        let (_, error) = await item("x")

        assertServerUnreachable(error)
        await fulfillment(of: [closed], timeout: 2)
        XCTAssertEqual(helloExits.reasons, [])
    }

    func testInvalidatingTheExtensionStopsTheListener() async throws {
        let app = try dial()
        await ping(app)
        extensionUnderTest.invalidate()

        let disconnected = await waitUntil { await !self.connection.isConnected }
        XCTAssertTrue(disconnected)
        let rings = bell.rings
        let start = Date()
        let (_, error) = await item("x")

        assertServerUnreachable(error)
        // refused at once, not after the 500 ms bell wait
        XCTAssertLessThan(Date().timeIntervalSince(start), 0.25)
        XCTAssertEqual(bell.rings, rings)
        XCTAssertEqual(rings, 0)
    }
}
