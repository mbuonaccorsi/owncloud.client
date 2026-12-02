// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

final class BackendConnectionTests: XCTestCase {
    /// itemForIdentifier through withBackend.
    private func fetchItem(_ connection: BackendConnection, _ identifier: String = "a") async throws -> [AnyHashable: Any] {
        try await connection.withBackend { proxy, finish in
            proxy.item(forIdentifier: identifier) { item, error in
                if let error {
                    finish(.failure(error))
                } else {
                    finish(.success(item ?? [:]))
                }
            }
        }
    }

    /// For tasks: a dictionary is not Sendable.
    private func fetchItemId(_ connection: BackendConnection, _ identifier: String = "a") async throws -> String? {
        try await fetchItem(connection, identifier)[OCFPItemIdKey] as? String
    }

    private func fetchItemError(_ connection: BackendConnection, _ identifier: String = "a") async -> Error? {
        do {
            _ = try await fetchItem(connection, identifier)
            return nil
        } catch {
            return error
        }
    }

    // MARK: Hello

    func testHelloOnceBeforeTheFirstCall() async throws {
        let backend = MockBackend()
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let item = try await fetchItem(connection, "one")
        XCTAssertEqual(item[OCFPItemIdKey] as? String, "one")
        _ = try await fetchItem(connection, "two")

        XCTAssertEqual(backend.calls, ["hello", "item", "item"])
        XCTAssertEqual(backend.helloArguments.count, 1)
        XCTAssertEqual(backend.helloArguments.first?.0, Int(OCFP_PROTOCOL_VERSION))
        XCTAssertEqual(backend.helloArguments.first?.1, testDomainIdentifier)
    }

    func testCallsDuringHelloWaitForItAndShareIt() async throws {
        let backend = MockBackend()
        // hold hello until every call is queued behind it
        let helloReply = HeldReply<(Bool, Int, String?, Error?)>()
        backend.hello = { _, _, reply in helloReply.hold { reply($0.0, $0.1, $0.2, $0.3) } }
        let (connection, _, _, _) = await makeConnectedBackend(backend, timing: .init(waitTimeout: .seconds(5), bellInterval: .seconds(1)),
                                                               greeted: false)

        async let first = fetchItem(connection, "1")
        async let second = fetchItem(connection, "2")
        async let third = fetchItem(connection, "3")
        let held = await waitUntil { helloReply.isHeld }
        XCTAssertTrue(held)
        helloReply.release((true, myProtocolVersion, "1.0", nil))
        _ = try await (first, second, third)

        XCTAssertEqual(backend.helloCount, 1)
        XCTAssertEqual(backend.calls.filter { $0 == "item" }.count, 3)
        XCTAssertEqual(backend.calls.first, "hello", "no call before the hello reply")
    }

    func testHelloIsSentAsSoonAsTheConnectionArrives() async throws {
        let backend = MockBackend()
        let (connection, _, _, bell) = await makeConnectedBackend(backend)

        XCTAssertEqual(backend.calls, ["hello"], "before any request")
        let connected = await connection.isConnected
        XCTAssertTrue(connected)
        XCTAssertEqual(bell.rings, 0)
    }

    func testEveryNewConnectionSaysHelloAgain() async throws {
        let backend = MockBackend()
        let (connection, firstLink, _, _) = await makeConnectedBackend(backend)
        _ = try await fetchItem(connection)

        firstLink.fail(BackendConnection.unreachable("test"))
        await connection.detach(firstLink)
        await connection.attach(BackendLink(channel: MockChannel(backend: backend)))
        _ = try await fetchItem(connection)

        XCTAssertEqual(backend.calls, ["hello", "item", "hello", "item"])
    }

    func testRefusedHelloFailsWaitingCallsWithServerUnreachableAndDropsTheConnection() async throws {
        let backend = MockBackend()
        backend.hello = { _, _, reply in reply(false, myProtocolVersion + 1, "2.0", nil) }
        let bell = Bell()
        let terminations = Terminations()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), ring: bell.ring,
                                           terminate: terminations.terminate)
        async let pending = fetchItemError(connection)
        _ = await waitUntil { bell.rings >= 1 }
        let channel = MockChannel(backend: backend)
        let link = BackendLink(channel: channel)

        let start = Date()
        await connection.attach(link)
        let error = await pending

        assertServerUnreachable(error)
        XCTAssertLessThan(Date().timeIntervalSince(start), 1.0, "at once, not at the timeout")
        XCTAssertEqual(backend.calls, ["hello"], "the call itself never reaches the backend")
        XCTAssertTrue(channel.isInvalidated)
        XCTAssertTrue(link.isFailed)
        let connected = await connection.isConnected
        XCTAssertFalse(connected)
        XCTAssertEqual(terminations.reasons.count, 1, "another protocol version: the extension exits")
        XCTAssertTrue(terminations.reasons.first?.contains("2.0") ?? false, "the reason names the app's version")
    }

    func testHelloErrorReplyFailsWaitingCallsWithServerUnreachableAndDropsTheConnection() async throws {
        let backend = MockBackend()
        backend.hello = { _, _, reply in reply(false, myProtocolVersion, nil, MockBackend.error(.unsupported, "wrong domain")) }
        let bell = Bell()
        let terminations = Terminations()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), ring: bell.ring,
                                           terminate: terminations.terminate)
        async let pending = fetchItemError(connection)
        _ = await waitUntil { bell.rings >= 1 }
        let channel = MockChannel(backend: backend)

        let start = Date()
        await connection.attach(BackendLink(channel: channel))

        assertServerUnreachable(await pending)
        XCTAssertLessThan(Date().timeIntervalSince(start), 1.0)
        XCTAssertTrue(channel.isInvalidated)
        XCTAssertEqual(terminations.reasons, [], "a refusal with an error (another domain) is no reason to exit")
    }

    // MARK: Hello ok = NO from a newer app: the extension exits

    func testAVersionMismatchWithNobodyWaitingStillExits() async throws {
        let backend = MockBackend()
        backend.hello = { _, _, reply in reply(false, myProtocolVersion + 1, nil, nil) }
        let terminations = Terminations()
        let (connection, link, channel, bell) = await makeConnectedBackend(backend, greeted: false, terminate: terminations.terminate)

        let exited = await waitUntil { !terminations.reasons.isEmpty }
        XCTAssertTrue(exited, "exits as soon as the app answers, not on the next request")
        XCTAssertEqual(terminations.reasons.count, 1)
        XCTAssertTrue(terminations.reasons.first?.contains("unknown version") ?? false)
        XCTAssertTrue(terminations.reasons.first?.contains("protocol version \(myProtocolVersion + 1)") ?? false, "names both versions")
        XCTAssertTrue(link.isFailed)
        XCTAssertTrue(channel.isInvalidated)
        let connected = await connection.isConnected
        XCTAssertFalse(connected)
        XCTAssertEqual(bell.rings, 0)
    }

    func testAVersionMismatchOfANewConnectionExitsEvenWithAGreetedOne() async throws {
        let oldBackend = MockBackend()
        let terminations = Terminations()
        let (connection, _, _, _) = await makeConnectedBackend(oldBackend, terminate: terminations.terminate)
        XCTAssertEqual(terminations.reasons, [])

        // the app was updated: its new connection speaks another protocol version than this binary
        let newBackend = MockBackend()
        newBackend.hello = { _, _, reply in reply(false, myProtocolVersion + 2, "3.0", nil) }
        await connection.attach(BackendLink(channel: MockChannel(backend: newBackend)))

        let exited = await waitUntil { terminations.reasons.count == 1 }
        XCTAssertTrue(exited)
        try await Task.sleep(for: .milliseconds(50))
        XCTAssertEqual(terminations.reasons.count, 1, "exactly once")
    }

    func testAnAcceptedHelloNeverExits() async throws {
        let terminations = Terminations()
        let backend = MockBackend()
        // whatever version the app names: it accepted
        backend.hello = { _, _, reply in reply(true, myProtocolVersion + 1, "2.0", nil) }
        let (connection, _, _, _) = await makeConnectedBackend(backend, terminate: terminations.terminate)
        _ = try await fetchItem(connection)
        XCTAssertEqual(terminations.reasons, [])
    }

    // MARK: Hello ok = NO from an older app: stay up, fail at once, ring rarely

    /// Waits long, rings fast while waiting, and at most every 300 ms for an updated app.
    private let outdatedTiming = BackendConnection.Timing(waitTimeout: .seconds(5), bellInterval: .milliseconds(50),
                                                          outdatedAppBellInterval: .milliseconds(300))

    func testAnOlderAppIsNoReasonToExitAndRequestsFailAtOnce() async throws {
        let backend = MockBackend()
        backend.hello = { _, _, reply in reply(false, myProtocolVersion - 1, "0.9", nil) }
        let bell = Bell()
        let terminations = Terminations()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: outdatedTiming, ring: bell.ring,
                                           terminate: terminations.terminate)
        async let waiting = fetchItemError(connection)
        _ = await waitUntil { bell.rings >= 1 }
        let channel = MockChannel(backend: backend)
        await connection.attach(BackendLink(channel: channel))

        assertServerUnreachable(await waiting)
        XCTAssertTrue(channel.isInvalidated, "the connection is dropped")
        XCTAssertEqual(terminations.reasons, [], "the extension stays up: relaunching would not help")
        try await Task.sleep(for: .milliseconds(100))
        let ringsBefore = bell.rings

        // later requests fail at once, without waiting for the 5 s timeout
        let start = Date()
        let first = await fetchItemError(connection)
        let second = await fetchItemError(connection)
        assertServerUnreachable(first)
        assertServerUnreachable(second)
        XCTAssertTrue(first?.localizedDescription.contains("older") ?? false, "says why: \(String(describing: first))")
        XCTAssertLessThan(Date().timeIntervalSince(start), 0.25)
        XCTAssertEqual(bell.rings, ringsBefore + 1, "one ring for both requests")
        XCTAssertEqual(backend.calls, ["hello"])

        // the bell rings again only after the interval
        try await Task.sleep(for: .milliseconds(350))
        assertServerUnreachable(await fetchItemError(connection))
        XCTAssertEqual(bell.rings, ringsBefore + 2)
        try await Task.sleep(for: .milliseconds(100))
        XCTAssertEqual(bell.rings, ringsBefore + 2, "no ringing in between")
    }

    func testAnUpdatedAppConnectingEndsTheOutdatedState() async throws {
        let oldApp = MockBackend()
        oldApp.hello = { _, _, reply in reply(false, myProtocolVersion - 1, "0.9", nil) }
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: outdatedTiming, ring: bell.ring,
                                           terminate: { XCTFail("terminated: \($0)") })
        await connection.attach(BackendLink(channel: MockChannel(backend: oldApp)))
        _ = await waitUntil { oldApp.helloCount == 1 }
        let refused = await waitUntil { await self.fetchItemError(connection) != nil }
        XCTAssertTrue(refused)

        let updatedApp = MockBackend()
        let updatedLink = BackendLink(channel: MockChannel(backend: updatedApp))
        await connection.attach(updatedLink)
        _ = await waitUntil { await connection.isConnected }
        let item = try await fetchItem(connection, "after-update")
        XCTAssertEqual(item[OCFPItemIdKey] as? String, "after-update")

        // and losing it waits for a connection again, as usual, instead of failing at once
        let ringsBefore = bell.rings
        updatedLink.fail(BackendConnection.unreachable("test"))
        await connection.detach(updatedLink)
        async let next = fetchItemId(connection, "next")
        let rang = await waitUntil { bell.rings >= ringsBefore + 2 }
        XCTAssertTrue(rang, "rings every bellInterval while waiting")
        await connection.attach(BackendLink(channel: MockChannel(backend: updatedApp)))
        let nextId = try await next
        XCTAssertEqual(nextId, "next")
    }

    func testAnOlderAppRefusingAGreetedConnectionsSuccessorLeavesTheCurrentOneServing() async throws {
        let current = MockBackend()
        let (connection, _, _, _) = await makeConnectedBackend(current)
        let oldApp = MockBackend()
        oldApp.hello = { _, _, reply in reply(false, myProtocolVersion - 1, "0.9", nil) }
        await connection.attach(BackendLink(channel: MockChannel(backend: oldApp)))
        _ = await waitUntil { oldApp.helloCount == 1 }
        try await Task.sleep(for: .milliseconds(50))

        let item = try await fetchItem(connection, "still")
        XCTAssertEqual(item[OCFPItemIdKey] as? String, "still")
        XCTAssertEqual(current.calls, ["hello", "item"])
    }

    // MARK: Hello ok = NO from an app of the same version: refused, nothing more

    func testTheSameVersionRefusingWithoutAnErrorDropsTheConnectionOnly() async throws {
        let backend = MockBackend()
        backend.hello = { _, _, reply in reply(false, myProtocolVersion, "1.0", nil) }
        let bell = Bell()
        let terminations = Terminations()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .milliseconds(400), bellInterval: .milliseconds(50)), ring: bell.ring,
                                           terminate: terminations.terminate)
        async let waiting = fetchItemError(connection)
        _ = await waitUntil { bell.rings >= 1 }
        let channel = MockChannel(backend: backend)
        await connection.attach(BackendLink(channel: channel))

        assertServerUnreachable(await waiting)
        XCTAssertTrue(channel.isInvalidated)
        XCTAssertEqual(terminations.reasons, [])

        // not the outdated state: the next request waits and rings as usual
        let start = Date()
        let rings = bell.rings
        assertServerUnreachable(await fetchItemError(connection))
        XCTAssertGreaterThanOrEqual(Date().timeIntervalSince(start), 0.35, "waited for the timeout")
        XCTAssertGreaterThanOrEqual(bell.rings, rings + 3)
    }

    // MARK: A new connection only counts once greeted

    func testANewConnectionDoesNotDisturbTheCurrentOneBeforeItsHelloReply() async throws {
        let oldBackend = MockBackend()
        let itemReply = HeldReply<([AnyHashable: Any]?, Error?)>()
        oldBackend.item = { _, reply in itemReply.hold { reply($0.0, $0.1) } }
        let (connection, oldLink, oldChannel, _) = await makeConnectedBackend(oldBackend)
        async let inFlight = fetchItem(connection, "old")
        _ = await waitUntil { itemReply.isHeld }

        // whoever connects next never answers hello
        let newBackend = MockBackend()
        let helloReply = HeldReply<(Bool, Int, String?, Error?)>()
        newBackend.hello = { _, _, reply in helloReply.hold { reply($0.0, $0.1, $0.2, $0.3) } }
        await connection.attach(BackendLink(channel: MockChannel(backend: newBackend)))
        _ = await waitUntil { helloReply.isHeld }

        XCTAssertFalse(oldChannel.isInvalidated)
        XCTAssertFalse(oldLink.isFailed)
        itemReply.release((MockBackend.file("old"), nil))
        let item = try await inFlight
        XCTAssertEqual(item[OCFPItemIdKey] as? String, "old", "the call in flight completes on the current connection")
        oldBackend.item = { identifier, reply in reply(MockBackend.file(identifier), nil) }
        _ = try await fetchItem(connection, "next")
        XCTAssertEqual(oldBackend.calls, ["hello", "item", "item"], "new calls still go to the current connection")
        XCTAssertEqual(newBackend.calls, ["hello"])
    }

    func testANewConnectionLostBeforeItsHelloReplyIsDiscardedSilently() async throws {
        let oldBackend = MockBackend()
        let (connection, oldLink, oldChannel, bell) = await makeConnectedBackend(oldBackend)

        let newBackend = MockBackend()
        let helloReply = HeldReply<(Bool, Int, String?, Error?)>()
        newBackend.hello = { _, _, reply in helloReply.hold { reply($0.0, $0.1, $0.2, $0.3) } }
        let newChannel = MockChannel(backend: newBackend)
        let newLink = BackendLink(channel: newChannel)
        await connection.attach(newLink)
        _ = await waitUntil { helloReply.isHeld }
        // what ServiceSource does on invalidation
        newLink.fail(BackendConnection.unreachable("test"))
        await connection.detach(newLink)
        // a late reply changes nothing
        helloReply.release((true, myProtocolVersion, "1.0", nil))

        XCTAssertTrue(newChannel.isInvalidated)
        XCTAssertFalse(oldChannel.isInvalidated)
        XCTAssertFalse(oldLink.isFailed)
        let item = try await fetchItem(connection, "x")
        XCTAssertEqual(item[OCFPItemIdKey] as? String, "x")
        XCTAssertEqual(oldBackend.calls, ["hello", "item"])
        XCTAssertEqual(bell.rings, 0)
    }

    func testAHelloReplyFailingThePeerCheckDiscardsTheNewConnection() async throws {
        let oldBackend = MockBackend()
        let (connection, _, oldChannel, _) = await makeConnectedBackend(oldBackend)

        let newBackend = MockBackend()
        let helloReply = HeldReply<(Bool, Int, String?, Error?)>()
        newBackend.hello = { _, _, reply in helloReply.hold { reply($0.0, $0.1, $0.2, $0.3) } }
        let newChannel = MockChannel(backend: newBackend)
        await connection.attach(BackendLink(channel: newChannel))
        _ = await waitUntil { helloReply.isHeld }
        // NSXPCConnection rejects a reply from a peer failing the code signing requirement through the error handler
        newChannel.failProxies(with: NSError(domain: NSCocoaErrorDomain, code: NSXPCConnectionCodeSigningRequirementFailure))

        let discarded = await waitUntil { newChannel.isInvalidated }
        XCTAssertTrue(discarded)
        XCTAssertFalse(oldChannel.isInvalidated)
        _ = try await fetchItem(connection)
        XCTAssertEqual(oldBackend.calls, ["hello", "item"])
    }

    func testAFailedLinkNotYetDetachedCountsAsNoConnection() async throws {
        let backend = MockBackend()
        let (connection, link, _, bell) = await makeConnectedBackend(backend, timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)))
        // the invalidation handler ran, detach() has not arrived yet
        link.fail(BackendConnection.unreachable("test"))

        async let item = fetchItem(connection, "y")
        let rang = await waitUntil { bell.rings >= 1 }
        XCTAssertTrue(rang, "waits and rings instead of failing at once")
        await connection.attach(BackendLink(channel: MockChannel(backend: backend)))

        let result = try await item
        XCTAssertEqual(result[OCFPItemIdKey] as? String, "y")
    }

    // MARK: Waiting for the app

    func testNoConnectionRingsTheBellRepeatedlyThenFailsWithServerUnreachable() async throws {
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: bell.ring, terminate: { _ in })

        let start = Date()
        let error = await fetchItemError(connection)
        let waited = Date().timeIntervalSince(start)

        assertServerUnreachable(error)
        XCTAssertGreaterThanOrEqual(waited, 0.45, "waits for the whole timeout")
        XCTAssertLessThan(waited, 2.0)
        XCTAssertGreaterThanOrEqual(bell.rings, 4, "rings at once and every interval")

        // the bell stops with the last waiter
        let rings = bell.rings
        try await Task.sleep(for: .milliseconds(300))
        XCTAssertLessThanOrEqual(bell.rings, rings + 1)
        let settled = bell.rings
        try await Task.sleep(for: .milliseconds(300))
        XCTAssertEqual(bell.rings, settled)
    }

    func testTheFirstRingIsImmediate() async throws {
        let bell = Bell()
        // the timeout ends the wait long before the first interval
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .milliseconds(300), bellInterval: .seconds(30)), ring: bell.ring, terminate: { _ in })

        assertServerUnreachable(await fetchItemError(connection))
        XCTAssertEqual(bell.rings, 1)
    }

    func testProductionTimingWaitsTenSecondsAndRingsEveryTwo() {
        let timing = BackendConnection.Timing()
        XCTAssertEqual(timing.waitTimeout, .seconds(10))
        XCTAssertEqual(timing.bellInterval, .seconds(2))
        XCTAssertEqual(timing.outdatedAppBellInterval, .seconds(60), "an outdated app: a ring a minute at most")
    }

    func testAConnectionArrivingMidWaitResumesTheCall() async throws {
        let bell = Bell()
        let backend = MockBackend()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), ring: bell.ring, terminate: { _ in })

        async let item = fetchItem(connection, "late")
        let rang = await waitUntil { bell.rings >= 2 }
        XCTAssertTrue(rang)
        let start = Date()
        await connection.attach(BackendLink(channel: MockChannel(backend: backend)))

        let result = try await item
        XCTAssertEqual(result[OCFPItemIdKey] as? String, "late")
        XCTAssertLessThan(Date().timeIntervalSince(start), 1.0, "resumes at once, not at the timeout")
        XCTAssertEqual(backend.calls, ["hello", "item"])

        // no more rings once connected
        let rings = bell.rings
        try await Task.sleep(for: .milliseconds(200))
        XCTAssertLessThanOrEqual(bell.rings, rings + 1)
    }

    func testAllWaitersResumeWithOneConnection() async throws {
        let bell = Bell()
        let backend = MockBackend()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), ring: bell.ring, terminate: { _ in })

        async let first = fetchItem(connection, "1")
        async let second = fetchItem(connection, "2")
        _ = await waitUntil { bell.rings >= 1 }
        await connection.attach(BackendLink(channel: MockChannel(backend: backend)))
        let (one, two) = try await (first, second)

        XCTAssertEqual(one[OCFPItemIdKey] as? String, "1")
        XCTAssertEqual(two[OCFPItemIdKey] as? String, "2")
        XCTAssertEqual(backend.helloCount, 1)
    }

    func testCancellingAWaitingCallEndsItAtOnceAndStopsTheBell() async throws {
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), ring: bell.ring, terminate: { _ in })
        let call = Task { try await self.fetchItemId(connection) }
        _ = await waitUntil { bell.rings >= 1 }

        let start = Date()
        call.cancel()
        let result = await call.result

        XCTAssertLessThan(Date().timeIntervalSince(start), 1.0)
        switch result {
        case .success:
            XCTFail("a cancelled wait does not succeed")
        case .failure(let error):
            assertError(error, NSCocoaErrorDomain, CocoaError.Code.userCancelled.rawValue)
        }
        try await Task.sleep(for: .milliseconds(100))
        let rings = bell.rings
        try await Task.sleep(for: .milliseconds(200))
        XCTAssertEqual(bell.rings, rings, "nobody waits: the bell stops")
    }

    func testCancellingOneWaitingCallKeepsTheOthersWaiting() async throws {
        let bell = Bell()
        let backend = MockBackend()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), ring: bell.ring, terminate: { _ in })
        let cancelled = Task { try await self.fetchItemId(connection, "cancelled") }
        let kept = Task { try await self.fetchItemId(connection, "kept") }
        _ = await waitUntil { bell.rings >= 1 }

        cancelled.cancel()
        _ = await cancelled.result
        let rings = bell.rings
        let stillRinging = await waitUntil { bell.rings > rings + 1 }
        XCTAssertTrue(stillRinging)
        await connection.attach(BackendLink(channel: MockChannel(backend: backend)))

        let item = try await kept.value
        XCTAssertEqual(item, "kept")
        XCTAssertEqual(backend.calls, ["hello", "item"])
    }

    func testAnAlreadyCancelledTaskDoesNotWait() async throws {
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), ring: bell.ring, terminate: { _ in })
        let call = Task {
            withUnsafeCurrentTask { $0?.cancel() }
            return try await self.fetchItemId(connection)
        }
        let start = Date()
        if case .failure(let error) = await call.result {
            assertError(error, NSCocoaErrorDomain, CocoaError.Code.userCancelled.rawValue)
        } else {
            XCTFail("a cancelled task does not succeed")
        }
        XCTAssertLessThan(Date().timeIntervalSince(start), 1.0)
    }

    func testConnectedCallsDoNotRing() async throws {
        let (connection, _, _, bell) = await makeConnectedBackend()
        _ = try await fetchItem(connection)
        XCTAssertEqual(bell.rings, 0)
    }

    // MARK: Losing the connection

    func testLosingTheConnectionFailsCallsInFlight() async throws {
        let backend = MockBackend()
        let itemReply = HeldReply<([AnyHashable: Any]?, Error?)>()
        backend.item = { _, reply in itemReply.hold { reply($0.0, $0.1) } }
        let (connection, link, channel, _) = await makeConnectedBackend(backend)

        async let pending = fetchItemError(connection)
        let held = await waitUntil { itemReply.isHeld }
        XCTAssertTrue(held)
        // what ServiceSource does on invalidation or interruption
        link.fail(BackendConnection.unreachable("test"))
        await connection.detach(link)

        let error = await pending
        assertServerUnreachable(error)
        XCTAssertTrue(channel.isInvalidated)
        let connected = await connection.isConnected
        XCTAssertFalse(connected)

        // a late reply of the lost connection is ignored
        itemReply.release((MockBackend.file("a"), nil))
    }

    func testACallAfterLosingTheConnectionWaitsForANewOne() async throws {
        let backend = MockBackend()
        let (connection, link, _, bell) = await makeConnectedBackend(backend)
        _ = try await fetchItem(connection)
        link.fail(BackendConnection.unreachable("test"))
        await connection.detach(link)

        let error = await fetchItemError(connection)
        assertServerUnreachable(error)
        XCTAssertGreaterThanOrEqual(bell.rings, 4)
    }

    func testAProxyErrorFailsTheCallWithServerUnreachable() async throws {
        let backend = MockBackend()
        let itemReply = HeldReply<([AnyHashable: Any]?, Error?)>()
        backend.item = { _, reply in itemReply.hold { reply($0.0, $0.1) } }
        let (connection, _, channel, _) = await makeConnectedBackend(backend)

        async let pending = fetchItemError(connection)
        _ = await waitUntil { itemReply.isHeld }
        channel.failProxies(with: NSError(domain: NSCocoaErrorDomain, code: NSXPCConnectionInterrupted))

        assertServerUnreachable(await pending)
    }

    func testBackendErrorsPassThroughUnchanged() async throws {
        let backend = MockBackend()
        backend.item = { _, reply in reply(nil, MockBackend.error(.noSuchItem, "gone")) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)

        let error = await fetchItemError(connection)
        assertError(error, OCFPErrorDomain, OCFPErrorCode.noSuchItem.rawValue)
        XCTAssertEqual(error?.nsError.localizedDescription, "gone")
    }

    func testALinkThatFailedBeforeItWasAttachedIsNotUsed() async throws {
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: bell.ring, terminate: { _ in })
        let channel = MockChannel(backend: MockBackend())
        let link = BackendLink(channel: channel)
        link.fail(BackendConnection.unreachable("test"))

        await connection.attach(link)

        let connected = await connection.isConnected
        XCTAssertFalse(connected)
        XCTAssertTrue(channel.isInvalidated)
    }

    func testANewConnectionReplacesTheCurrentOne() async throws {
        let backend = MockBackend()
        let (connection, oldLink, oldChannel, _) = await makeConnectedBackend(backend)
        _ = try await fetchItem(connection)

        let newChannel = MockChannel(backend: backend)
        await connection.attach(BackendLink(channel: newChannel))
        let replaced = await waitUntil { oldChannel.isInvalidated }

        XCTAssertTrue(replaced, "once the new connection is greeted")
        XCTAssertTrue(oldLink.isFailed)
        XCTAssertFalse(newChannel.isInvalidated)
        _ = try await fetchItem(connection)
        XCTAssertEqual(backend.helloCount, 2)
    }

    func testDetachingAnOldLinkKeepsTheCurrentOne() async throws {
        let backend = MockBackend()
        let (connection, oldLink, oldChannel, _) = await makeConnectedBackend(backend)
        await connection.attach(BackendLink(channel: MockChannel(backend: backend)))
        _ = await waitUntil { oldChannel.isInvalidated }

        await connection.detach(oldLink)

        let connected = await connection.isConnected
        XCTAssertTrue(connected)
    }

    // MARK: Invalidation

    func testInvalidateFailsWaitersAndRefusesLaterCalls() async throws {
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier,
                                           timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), ring: bell.ring, terminate: { _ in })
        async let waiting = fetchItemError(connection)
        _ = await waitUntil { bell.rings >= 1 }

        let start = Date()
        await connection.invalidate()
        assertServerUnreachable(await waiting)
        XCTAssertLessThan(Date().timeIntervalSince(start), 1.0)

        let rings = bell.rings
        assertServerUnreachable(await fetchItemError(connection))
        XCTAssertLessThanOrEqual(bell.rings, rings + 1, "an invalidated connection does not ring")

        // a connection arriving after invalidation is refused
        let channel = MockChannel(backend: MockBackend())
        await connection.attach(BackendLink(channel: channel))
        XCTAssertTrue(channel.isInvalidated)
    }

    func testInvalidateDropsTheConnection() async throws {
        let (connection, link, channel, _) = await makeConnectedBackend()
        await connection.invalidate()
        XCTAssertTrue(channel.isInvalidated)
        XCTAssertTrue(link.isFailed)
    }

    // MARK: Messages without a reply

    func testSendIfConnectedNeedsAGreetedConnection() async throws {
        let backend = MockBackend()
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: bell.ring, terminate: { _ in })

        await connection.sendIfConnected { $0.cancelTransfer("t1") }
        XCTAssertEqual(backend.cancelledTransfers, [])
        XCTAssertEqual(bell.rings, 0, "does not wait for a connection")

        let helloReply = HeldReply<(Bool, Int, String?, Error?)>()
        backend.hello = { _, _, reply in helloReply.hold { reply($0.0, $0.1, $0.2, $0.3) } }
        await connection.attach(BackendLink(channel: MockChannel(backend: backend)))
        _ = await waitUntil { helloReply.isHeld }
        await connection.sendIfConnected { $0.cancelTransfer("t2") }
        XCTAssertEqual(backend.cancelledTransfers, [], "not before the hello reply")

        helloReply.release((true, myProtocolVersion, "1.0", nil))
        _ = await waitUntil { await connection.isConnected }
        await connection.sendIfConnected { $0.cancelTransfer("t3") }
        XCTAssertEqual(backend.cancelledTransfers, ["t3"])
    }
}

/// Holds a reply until the test releases it.
final class HeldReply<Value>: @unchecked Sendable {
    private let lock = NSLock()
    private var send: ((Value) -> Void)?

    var isHeld: Bool { lock.withLock { send != nil } }

    func hold(_ send: @escaping (Value) -> Void) {
        lock.withLock { self.send = send }
    }

    func release(_ value: Value) {
        let send = lock.withLock { self.send }
        send?(value)
    }
}
