// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

/// Every action identifier against every way the app, the connection or the user can end it: the
/// completion handler runs exactly once, with the error the system should show.
final class PerformActionMatrixTests: XCTestCase {
    private static let unknown = NSFileProviderExtensionActionIdentifier("com.example.unknown")
    private let actions = [CustomAction.pin, CustomAction.unpin, PerformActionMatrixTests.unknown]

    private final class Completions: @unchecked Sendable {
        private let lock = NSLock()
        private var _errors: [Error?] = []
        var count: Int { lock.withLock { _errors.count } }
        var first: Error? { lock.withLock { _errors.first ?? nil } }
        func complete(_ error: Error?) { lock.withLock { _errors.append(error) } }
    }

    private func makeExtension(_ connection: BackendConnection) throws -> FileProviderExtension {
        let directory = try makeTemporaryDirectory(self)
        return FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                     configuration: makeConfiguration(), backend: connection,
                                     temporaryDirectory: { directory }, terminate: { _ in XCTFail("terminated") })
    }

    private func start(_ ext: FileProviderExtension, _ action: NSFileProviderExtensionActionIdentifier) -> (Progress, Completions) {
        let completions = Completions()
        let progress = ext.performAction(identifier: action, onItemsWithIdentifiers: [NSFileProviderItemIdentifier("a"), NSFileProviderItemIdentifier("b")],
                                         completionHandler: completions.complete)
        return (progress, completions)
    }

    /// Waits for the first completion, then for a while longer: a second one would show.
    private func settle(_ completions: Completions, _ message: String) async -> Bool {
        let completed = await waitUntil(timeout: 3) { completions.count >= 1 }
        XCTAssertTrue(completed, "\(message): completed")
        try? await Task.sleep(for: .milliseconds(150))
        XCTAssertEqual(completions.count, 1, "\(message): completed exactly once")
        return completed
    }

    private func expectedUnsupported(_ error: Error?, _ action: NSFileProviderExtensionActionIdentifier, _ message: String) {
        assertError(error, NSCocoaErrorDomain, CocoaError.featureUnsupported.rawValue)
        if action == Self.unknown {
            XCTAssertTrue(error?.localizedDescription.contains(action.rawValue) ?? false, "\(message): names the action id: \(String(describing: error))")
        } else {
            XCTAssertTrue(error?.localizedDescription.contains(CustomAction.name(of: action)) ?? false, "\(message): names the action: \(String(describing: error))")
        }
    }

    func testEveryActionAgainstEveryReplyOfTheApp() async throws {
        let replies: [(String, Error?)] = [
            ("success", nil),
            ("unsupported", MockBackend.error(.unsupported, "technical text")),
            ("notPermitted", MockBackend.error(.notPermitted)),
            ("noSuchItem", MockBackend.error(.noSuchItem)),
        ]
        for action in actions {
            for (name, reply) in replies {
                let message = "\(action.rawValue) / \(name)"
                let backend = MockBackend()
                backend.performAction = { _, _, answer in answer(reply) }
                let (connection, _, _, _) = await makeConnectedBackend(backend)
                let ext = try makeExtension(connection)

                let (_, completions) = start(ext, action)
                _ = await settle(completions, message)

                if action == Self.unknown {
                    expectedUnsupported(completions.first, action, message)
                    XCTAssertEqual(backend.actions.count, 0, "\(message): the app is not asked about an action it does not have")
                    continue
                }
                XCTAssertEqual(backend.actions.map(\.identifier), [action.rawValue], "\(message): asked once")
                XCTAssertEqual(backend.actions.first?.items, ["a", "b"], message)
                switch name {
                case "success":
                    XCTAssertNil(completions.first, message)
                case "unsupported":
                    expectedUnsupported(completions.first, action, message)
                    XCTAssertFalse(completions.first?.localizedDescription.contains("technical text") ?? true, "\(message): not the app's text")
                case "notPermitted":
                    assertError(completions.first, NSCocoaErrorDomain, CocoaError.fileWriteNoPermission.rawValue)
                default:
                    assertError(completions.first, NSFileProviderErrorDomain, NSFileProviderError.Code.noSuchItem.rawValue)
                }
            }
        }
    }

    func testEveryActionWithoutAConnectionTheAppRefusedOrTheAppTooOld() async throws {
        for action in actions {
            // nobody connected at all
            do {
                let bell = Bell()
                let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: bell.ring, terminate: { XCTFail("terminated: \($0)") })
                let (_, completions) = start(try makeExtension(connection), action)
                _ = await settle(completions, "\(action.rawValue) / no connection")
                if action == Self.unknown {
                    expectedUnsupported(completions.first, action, "no connection")
                } else {
                    assertServerUnreachable(completions.first)
                }
            }
            // the app refuses (another domain): the wait ends with it
            do {
                let backend = MockBackend()
                backend.hello = { _, _, reply in reply(false, myProtocolVersion, nil, MockBackend.error(.unsupported, "another domain")) }
                let (connection, _, _, _) = await makeConnectedBackend(backend, greeted: false)
                let (_, completions) = start(try makeExtension(connection), action)
                _ = await settle(completions, "\(action.rawValue) / refused")
                if action == Self.unknown {
                    expectedUnsupported(completions.first, action, "refused")
                } else {
                    assertServerUnreachable(completions.first)
                    XCTAssertEqual(backend.actions.count, 0)
                }
                XCTAssertEqual(backend.calls, ["hello"], "a refused connection is asked nothing more")
            }
            // an older app: at once, and the action is never sent
            do {
                let backend = MockBackend()
                backend.hello = { _, _, reply in reply(false, myProtocolVersion - 1, "0.9", nil) }
                let (connection, _, _, _) = await makeConnectedBackend(backend, greeted: false)
                _ = await waitUntil { backend.helloCount == 1 }
                let started = Date()
                let (_, completions) = start(try makeExtension(connection), action)
                _ = await settle(completions, "\(action.rawValue) / app older")
                if action != Self.unknown {
                    assertServerUnreachable(completions.first)
                    XCTAssertEqual(backend.actions.count, 0)
                    XCTAssertLessThan(Date().timeIntervalSince(started), 0.45, "an outdated app fails the request at once, not after the wait")
                }
            }
        }
    }

    func testEveryActionOnAConnectionLostMidFlightFailsServerUnreachableOnce() async throws {
        for action in [CustomAction.pin, CustomAction.unpin] {
            let backend = MockBackend()
            let arrived = expectation(description: "\(action.rawValue) reached the app")
            nonisolated(unsafe) var lateReply: ((Error?) -> Void)?
            backend.performAction = { _, _, reply in
                lateReply = reply
                arrived.fulfill()
            }
            let (connection, link, _, _) = await makeConnectedBackend(backend)
            let (_, completions) = start(try makeExtension(connection), action)
            await fulfillment(of: [arrived], timeout: 3)

            await connection.detach(link)
            _ = await settle(completions, "\(action.rawValue) / lost")
            lateReply?(nil)
            try await Task.sleep(for: .milliseconds(100))

            assertServerUnreachable(completions.first)
            XCTAssertEqual(completions.count, 1, "\(action.rawValue): the late reply is dropped")
        }
    }

    func testEveryActionCancelledMidFlightCompletesOnceWithUserCancelled() async throws {
        for action in actions {
            let backend = MockBackend()
            nonisolated(unsafe) var lateReply: ((Error?) -> Void)?
            backend.performAction = { _, _, reply in lateReply = reply }
            let (connection, _, _, _) = await makeConnectedBackend(backend)
            let (progress, completions) = start(try makeExtension(connection), action)
            if action != Self.unknown {
                let arrived = await waitUntil { backend.actions.count == 1 }
                XCTAssertTrue(arrived, "\(action.rawValue) reached the app")
            }
            let early = completions.count

            progress.cancel()
            progress.cancel()
            _ = await settle(completions, "\(action.rawValue) / cancelled")
            lateReply?(MockBackend.error(.notPermitted))
            try await Task.sleep(for: .milliseconds(100))

            XCTAssertEqual(completions.count, 1, "\(action.rawValue): once, the late reply dropped")
            if action == Self.unknown || early == 1 {
                // an unknown action was refused before it could be cancelled
                expectedUnsupported(completions.first, action, "unknown")
            } else {
                assertError(completions.first, NSCocoaErrorDomain, CocoaError.userCancelled.rawValue)
            }
        }
    }

    func testCancellingWhileWaitingForTheAppCompletesOnceAndTheTimeoutDoesNotCompleteAgain() async throws {
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: bell.ring, terminate: { XCTFail("terminated: \($0)") })
        let (progress, completions) = start(try makeExtension(connection), CustomAction.pin)
        _ = await waitUntil { bell.rings > 0 }

        progress.cancel()
        _ = await settle(completions, "cancelled while waiting")
        // past the wait's timeout (500 ms)
        try await Task.sleep(for: .milliseconds(700))

        assertError(completions.first, NSCocoaErrorDomain, CocoaError.userCancelled.rawValue)
        XCTAssertEqual(completions.count, 1)
    }

    func testCancellingAfterTheCompletionChangesNothing() async throws {
        let backend = MockBackend()
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let (progress, completions) = start(try makeExtension(connection), CustomAction.unpin)
        _ = await settle(completions, "done")

        progress.cancel()
        try await Task.sleep(for: .milliseconds(100))

        XCTAssertNil(completions.first)
        XCTAssertEqual(completions.count, 1)
    }

    func testManyActionsAtOnceEachCompleteOnceWithTheirOwnResult() async throws {
        let backend = MockBackend()
        backend.performAction = { identifier, items, reply in
            // the answer depends on the request, delivered late and out of order
            let error: Error? = items.first == "deny" ? MockBackend.error(.notPermitted) : nil
            DispatchQueue.global().asyncAfter(deadline: .now() + .milliseconds(identifier.hasSuffix("pin") && !identifier.hasSuffix("unpin") ? 20 : 1)) { reply(error) }
        }
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let ext = try makeExtension(connection)
        var results: [(Completions, Bool)] = []
        for index in 0 ..< 20 {
            let completions = Completions()
            let denied = index % 3 == 0
            _ = ext.performAction(identifier: index % 2 == 0 ? CustomAction.pin : CustomAction.unpin,
                                  onItemsWithIdentifiers: [NSFileProviderItemIdentifier(denied ? "deny" : "ok\(index)")], completionHandler: completions.complete)
            results.append((completions, denied))
        }
        let done = await waitUntil(timeout: 5) { results.allSatisfy { $0.0.count >= 1 } }
        XCTAssertTrue(done)
        try await Task.sleep(for: .milliseconds(150))

        for (index, (completions, denied)) in results.enumerated() {
            XCTAssertEqual(completions.count, 1, "action \(index)")
            if denied {
                assertError(completions.first, NSCocoaErrorDomain, CocoaError.fileWriteNoPermission.rawValue)
            } else {
                XCTAssertNil(completions.first, "action \(index)")
            }
        }
    }
}
