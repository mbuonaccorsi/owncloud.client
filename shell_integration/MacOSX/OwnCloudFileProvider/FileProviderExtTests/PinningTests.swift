// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

/// "Always Keep Downloaded" and its inverse: the Finder actions, their forwarding to the app, the
/// pinned badge, and their Info.plist entries.
final class PinningTests: XCTestCase {
    private func makeExtension(_ backend: MockBackend = MockBackend()) async throws -> FileProviderExtension {
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let directory = try makeTemporaryDirectory(self)
        return FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                     configuration: makeConfiguration(), backend: connection,
                                     temporaryDirectory: { directory }, terminate: { _ in XCTFail("terminated") })
    }

    /// Counts the completions of one performAction.
    private final class ActionResult: @unchecked Sendable {
        private let lock = NSLock()
        private var _errors: [Error?] = []
        let done: XCTestExpectation

        init(_ testCase: XCTestCase) {
            done = testCase.expectation(description: "action completed")
        }

        var count: Int { lock.withLock { _errors.count } }
        var error: Error? { lock.withLock { _errors.first ?? nil } }

        func complete(_ error: Error?) {
            let first: Bool = lock.withLock {
                _errors.append(error)
                return _errors.count == 1
            }
            if first {
                done.fulfill()
            }
        }
    }

    private func perform(_ ext: FileProviderExtension, _ action: NSFileProviderExtensionActionIdentifier, on items: [String]) async -> ActionResult {
        let result = ActionResult(self)
        _ = ext.performAction(identifier: action, onItemsWithIdentifiers: items.map { NSFileProviderItemIdentifier($0) }, completionHandler: result.complete)
        await fulfillment(of: [result.done], timeout: 3)
        return result
    }

    // MARK: Actions

    func testPinAndUnpinAreForwardedUnchanged() async throws {
        let backend = MockBackend()
        let ext = try await makeExtension(backend)

        let pinned = await perform(ext, CustomAction.pin, on: ["a", "dir/b ü", OCFPRootContainerId])
        let unpinned = await perform(ext, CustomAction.unpin, on: ["a"])

        XCTAssertNil(pinned.error)
        XCTAssertNil(unpinned.error)
        XCTAssertEqual(backend.actions.map(\.identifier), ["com.owncloud.fileprovider.action.pin", "com.owncloud.fileprovider.action.unpin"])
        XCTAssertEqual(backend.actions.first?.items, ["a", "dir/b ü", OCFPRootContainerId], "identifiers by raw value, in order")
        XCTAssertEqual(backend.actions.last?.items, ["a"])
        XCTAssertEqual(backend.calls, ["hello", "performAction", "performAction"])
    }

    func testAnUnsupportedActionIsAFeatureUnsupportedErrorNamingTheAction() async throws {
        let backend = MockBackend()
        backend.performAction = { _, _, reply in reply(MockBackend.error(.unsupported, "performAction: not implemented")) }
        let ext = try await makeExtension(backend)

        let result = await perform(ext, CustomAction.pin, on: ["a"])
        try await Task.sleep(for: .milliseconds(100))

        assertError(result.error, NSCocoaErrorDomain, CocoaError.featureUnsupported.rawValue)
        let message = try XCTUnwrap(result.error?.localizedDescription)
        XCTAssertTrue(message.contains("Always Keep Downloaded"), "the message names the action: \(message)")
        XCTAssertFalse(message.contains("performAction"), "not the app's technical text: \(message)")
        let underlying = try XCTUnwrap(result.error?.nsError.userInfo[NSUnderlyingErrorKey] as? NSError)
        XCTAssertEqual(underlying.domain, OCFPErrorDomain)
        XCTAssertEqual(underlying.code, OCFPErrorCode.unsupported.rawValue)
        XCTAssertEqual(result.count, 1, "completed once")
        XCTAssertEqual(backend.actions.count, 1, "asked once, never retried")

        let unpin = await perform(ext, CustomAction.unpin, on: ["a"])
        XCTAssertTrue(try XCTUnwrap(unpin.error?.localizedDescription).contains("Don't Keep Downloaded"))
    }

    func testOtherBackendErrorsAreMappedAsUsual() async throws {
        let backend = MockBackend()
        var replies: [Error] = [MockBackend.error(.notPermitted), MockBackend.error(.noSuchItem), MockBackend.error(.serverUnreachable)]
        backend.performAction = { _, _, reply in reply(replies.removeFirst()) }
        let ext = try await makeExtension(backend)

        let notPermitted = await perform(ext, CustomAction.pin, on: ["a"])
        let noSuchItem = await perform(ext, CustomAction.pin, on: ["a"])
        let unreachable = await perform(ext, CustomAction.pin, on: ["a"])

        assertError(notPermitted.error, NSCocoaErrorDomain, CocoaError.fileWriteNoPermission.rawValue)
        assertError(noSuchItem.error, NSFileProviderErrorDomain, NSFileProviderError.Code.noSuchItem.rawValue)
        assertServerUnreachable(unreachable.error)
    }

    func testAnUnknownActionFailsWithoutAskingTheApp() async throws {
        let backend = MockBackend()
        let ext = try await makeExtension(backend)

        let result = await perform(ext, NSFileProviderExtensionActionIdentifier("com.example.other"), on: ["a"])

        assertError(result.error, NSCocoaErrorDomain, CocoaError.featureUnsupported.rawValue)
        XCTAssertEqual(backend.actions.count, 0)
    }

    func testWithoutTheAppTheActionFailsServerUnreachable() async throws {
        // no connection from the app at all: the wait ends after fastTiming.waitTimeout
        let bell = Bell()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: bell.ring, terminate: { XCTFail("terminated: \($0)") })
        let directory = try makeTemporaryDirectory(self)
        let ext = FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                        configuration: makeConfiguration(), backend: connection,
                                        temporaryDirectory: { directory }, terminate: { _ in XCTFail("terminated") })

        let result = await perform(ext, CustomAction.pin, on: ["a"])

        assertServerUnreachable(result.error)
        XCTAssertGreaterThan(bell.rings, 0, "the app was called for")
        XCTAssertEqual(result.count, 1)
    }

    func testCancellingCompletesOnceWithUserCancelled() async throws {
        let backend = MockBackend()
        let replyLater = expectation(description: "the app got the action")
        nonisolated(unsafe) var pendingReply: ((Error?) -> Void)?
        backend.performAction = { _, _, reply in
            pendingReply = reply
            replyLater.fulfill()
        }
        let ext = try await makeExtension(backend)

        let result = ActionResult(self)
        let progress = ext.performAction(identifier: CustomAction.pin, onItemsWithIdentifiers: [NSFileProviderItemIdentifier("a")], completionHandler: result.complete)
        await fulfillment(of: [replyLater], timeout: 3)
        progress.cancel()
        await fulfillment(of: [result.done], timeout: 3)
        pendingReply?(nil)
        try await Task.sleep(for: .milliseconds(100))

        assertError(result.error, NSCocoaErrorDomain, CocoaError.userCancelled.rawValue)
        XCTAssertEqual(result.count, 1, "the app's late reply is dropped")
    }

    // MARK: The badge

    func testOnlyAPinnedItemCarriesTheBadge() throws {
        var dictionary = MockBackend.file("a")
        let plain = try XCTUnwrap(Item(dictionary: dictionary))
        dictionary[OCFPItemPinnedKey] = true
        dictionary[OCFPItemContentPolicyKey] = NSNumber(value: OCFPContentPolicy.eagerKeep.rawValue)
        let pinned = try XCTUnwrap(Item(dictionary: dictionary))

        XCTAssertNil(plain.decorations)
        XCTAssertEqual(pinned.decorations, [Item.pinnedDecoration])
        XCTAssertEqual(Item.pinnedDecoration.rawValue, (Bundle.main.bundleIdentifier ?? "") + ".pinned")
        XCTAssertEqual(pinned.contentPolicy, .downloadEagerlyAndKeepDownloaded, "the policy is the app's")
        XCTAssertEqual(plain.userInfo?[Item.pinnedUserInfoKey] as? Bool, false)
        XCTAssertEqual(pinned.userInfo?[Item.pinnedUserInfoKey] as? Bool, true)
    }

    func testThePinnedFlagAndThePolicyAreIndependent() throws {
        // the app decides the policy of a pinned item's children (inherited); the badge is only the item's own flag
        var dictionary = MockBackend.file("child")
        dictionary[OCFPItemContentPolicyKey] = NSNumber(value: OCFPContentPolicy.inherited.rawValue)
        dictionary[OCFPItemPinnedKey] = false
        let child = try XCTUnwrap(Item(dictionary: dictionary))
        XCTAssertNil(child.decorations)
        XCTAssertEqual(child.contentPolicy, .inherited)

        // a dictionary without the key: not pinned
        dictionary.removeValue(forKey: OCFPItemPinnedKey)
        XCTAssertNil(try XCTUnwrap(Item(dictionary: dictionary)).decorations)
    }

    // MARK: Info.plist

    private func extensionAttributes() throws -> [String: Any] {
        let plist = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("FileProviderExt/Info.plist")
        let info = try XCTUnwrap(try PropertyListSerialization.propertyList(from: Data(contentsOf: plist), format: nil) as? [String: Any])
        return try XCTUnwrap(info["NSExtension"] as? [String: Any])
    }

    private func actionEntries() throws -> [String: [String: Any]] {
        let actions = try XCTUnwrap(try extensionAttributes()["NSExtensionFileProviderActions"] as? [[String: Any]])
        return Dictionary(uniqueKeysWithValues: try actions.map { (try XCTUnwrap($0["NSExtensionFileProviderActionIdentifier"] as? String), $0) })
    }

    /// One source for the identifiers: OCFileProviderKeys.h, which the app's backend mirrors (static_asserted in
    /// xpcbackendadapter_mac.mm, SpaceBackend's test checks the plist too); Info.plist can't include it and spells them out.
    func testActionIdentifiersAreTheSharedHeadersInSwiftAndInfoPlist() throws {
        XCTAssertEqual(CustomAction.pin.rawValue, OCFPActionPinIdentifier)
        XCTAssertEqual(CustomAction.unpin.rawValue, OCFPActionUnpinIdentifier)
        XCTAssertEqual(OCFPActionPinIdentifier, "com.owncloud.fileprovider.action.pin")
        XCTAssertEqual(OCFPActionUnpinIdentifier, "com.owncloud.fileprovider.action.unpin")
        XCTAssertEqual(Set(try actionEntries().keys), [OCFPActionPinIdentifier, OCFPActionUnpinIdentifier])
    }

    func testInfoPlistDeclaresBothActionsWithTheirNames() throws {
        let entries = try actionEntries()

        XCTAssertEqual(Set(entries.keys), Set(CustomAction.all.map(\.rawValue)))
        for action in CustomAction.all {
            XCTAssertEqual(entries[action.rawValue]?["NSExtensionFileProviderActionName"] as? String, CustomAction.name(of: action))
        }
    }

    func testTheActivationRulesFollowThePinnedState() throws {
        let entries = try actionEntries()
        let pinRule = NSPredicate(format: try XCTUnwrap(entries[CustomAction.pin.rawValue]?["NSExtensionFileProviderActionActivationRule"] as? String))
        let unpinRule = NSPredicate(format: try XCTUnwrap(entries[CustomAction.unpin.rawValue]?["NSExtensionFileProviderActionActivationRule"] as? String))

        func selection(_ pinned: [Bool?]) throws -> [String: Any] {
            // as the system sees the items: their userInfo
            ["fileproviderItems": try pinned.map { flag -> [String: Any] in
                var dictionary = MockBackend.file(UUID().uuidString)
                if let flag {
                    dictionary[OCFPItemPinnedKey] = flag
                }
                return ["userInfo": try XCTUnwrap(Item(dictionary: dictionary)).userInfo ?? [:]]
            }]
        }

        XCTAssertTrue(pinRule.evaluate(with: try selection([false])), "pin offered for an unpinned item")
        XCTAssertFalse(unpinRule.evaluate(with: try selection([false])))
        XCTAssertFalse(pinRule.evaluate(with: try selection([true])))
        XCTAssertTrue(unpinRule.evaluate(with: try selection([true])), "unpin offered for a pinned item")
        XCTAssertTrue(pinRule.evaluate(with: try selection([true, false])), "a mixed selection offers both")
        XCTAssertTrue(unpinRule.evaluate(with: try selection([true, false])))
        XCTAssertTrue(pinRule.evaluate(with: try selection([nil])), "an item without the flag is not pinned")
        XCTAssertFalse(unpinRule.evaluate(with: try selection([nil])))
        XCTAssertTrue(pinRule.evaluate(with: ["fileproviderItems": [[String: Any]()]]), "an item without userInfo is not pinned")
        XCTAssertFalse(pinRule.evaluate(with: ["fileproviderItems": [[String: Any]]()]), "nothing selected, nothing offered")
    }

    func testInfoPlistDeclaresThePinnedBadge() throws {
        let decorations = try XCTUnwrap(try extensionAttributes()["NSFileProviderDecorations"] as? [[String: Any]])

        XCTAssertEqual(decorations.count, 1)
        let badge = try XCTUnwrap(decorations.first)
        XCTAssertEqual(badge["Identifier"] as? String, "$(PRODUCT_BUNDLE_IDENTIFIER)" + Item.pinnedDecorationSuffix,
                       "the identifier Item.pinnedDecoration builds from the extension's bundle id")
        XCTAssertEqual(badge["Category"] as? String, "Badge")
        XCTAssertTrue((badge["BadgeImageType"] as? String)?.hasPrefix("com.apple.icon-decoration.badge.") ?? false)
        XCTAssertEqual(badge["Label"] as? String, CustomAction.name(of: CustomAction.pin))
    }
}
