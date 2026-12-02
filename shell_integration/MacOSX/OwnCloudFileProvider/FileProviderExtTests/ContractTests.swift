// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

/// The cross-boundary contract: dictionaries built the way the app's
/// Xpc::toDictionary (xpcbackendadapter_mac.mm) builds them, every value an
/// NSNumber / NSString / NSData of the type documented in OCFileProviderKeys.h,
/// are what the extension's Item and Enumerator are given. Nothing here may
/// depend on how MockBackend.file happens to build items.
final class ContractTests: XCTestCase {
    /// As Xpc::toDictionary emits an item: all twelve keys, with the C++ types.
    private func appItem(id: String = "00000042ocabc", parent: String = "00000001ocroot", name: String = "Report.pdf", isDir: Bool = false,
                         size: Int64 = 1234, mtime: Int64 = 1_700_000_123, contentVersion: Data = Data("SHA1:abc".utf8),
                         metadataVersion: Data = Data("\"etag\":3".utf8), capabilities: UInt = 0x4D, shared: Bool = false,
                         policy: Int = 0, pinned: Bool = false) -> NSDictionary {
        [
            OCFPItemIdKey: id as NSString,
            OCFPItemParentIdKey: parent as NSString,
            OCFPItemFilenameKey: name as NSString,
            OCFPItemIsDirKey: NSNumber(value: isDir),
            OCFPItemSizeKey: NSNumber(value: size),
            OCFPItemMtimeKey: NSNumber(value: mtime),
            OCFPItemContentVersionKey: contentVersion as NSData,
            OCFPItemMetadataVersionKey: metadataVersion as NSData,
            OCFPItemCapabilitiesKey: NSNumber(value: capabilities),
            OCFPItemSharedKey: NSNumber(value: shared),
            OCFPItemContentPolicyKey: NSNumber(value: policy),
            OCFPItemPinnedKey: NSNumber(value: pinned),
        ]
    }

    private func parse(_ dictionary: NSDictionary, file: StaticString = #filePath, line: UInt = #line) throws -> Item {
        try XCTUnwrap(Item(dictionary: dictionary as! [AnyHashable: Any]), "the extension accepts what the app sends", file: file, line: line)
    }

    // MARK: Item

    func testNamesKeepTheirUnicodeNormalisationForm() throws {
        // macOS file systems hand out NFD; the extension must not renormalise (Swift == would not notice)
        let nfd = "Ame\u{0301}lie Mu\u{0308}ller.txt"
        let nfc = "Am\u{00E9}lie M\u{00FC}ller.txt"
        XCTAssertNotEqual(Array(nfd.unicodeScalars), Array(nfc.unicodeScalars))

        let decomposed = try parse(appItem(name: nfd))
        let composed = try parse(appItem(name: nfc))

        XCTAssertEqual(Array(decomposed.filename.unicodeScalars), Array(nfd.unicodeScalars))
        XCTAssertEqual(Array(composed.filename.unicodeScalars), Array(nfc.unicodeScalars))
        XCTAssertEqual(decomposed.contentType, .plainText, "the type is found through an NFD name too")
    }

    func testIdentifiersPassUnchanged() throws {
        let item = try parse(appItem(id: "00000042ocab c/ü", parent: OCFPWorkingSetContainerId))

        XCTAssertEqual(item.itemIdentifier.rawValue, "00000042ocab c/ü")
        XCTAssertEqual(item.parentItemIdentifier, .workingSet)
    }

    func testSizeAndMtimeExtremes() throws {
        let empty = try parse(appItem(size: 0, mtime: 0))
        XCTAssertEqual(empty.documentSize?.int64Value, 0, "an empty file has size 0, not no size")
        XCTAssertEqual(empty.contentModificationDate, Date(timeIntervalSince1970: 0), "mtime 0 is the epoch, not no date")

        let huge = try parse(appItem(size: Int64.max, mtime: 4_102_444_800))
        XCTAssertEqual(huge.documentSize?.int64Value, Int64.max)
        XCTAssertEqual(huge.contentModificationDate, Date(timeIntervalSince1970: 4_102_444_800), "mtime is in seconds")
    }

    func testEmptyVersionsStayEmpty() throws {
        let item = try parse(appItem(contentVersion: Data(), metadataVersion: Data()))

        XCTAssertEqual(item.itemVersion.contentVersion, Data())
        XCTAssertEqual(item.itemVersion.metadataVersion, Data())
    }

    func testBinaryVersionsPassByteForByte() throws {
        let content = Data([0x00, 0xFF, 0x0A, 0x80, 0x00])
        let metadata = Data((0 ..< 255).map { UInt8($0) })
        let item = try parse(appItem(contentVersion: content, metadataVersion: metadata))

        XCTAssertEqual(item.itemVersion.contentVersion, content)
        XCTAssertEqual(item.itemVersion.metadataVersion, metadata)
    }

    func testEverySDKCapabilityBitPassesThrough() throws {
        for bit in 0 ..< 8 {
            let raw = UInt(1) << bit
            XCTAssertEqual(try parse(appItem(capabilities: raw)).capabilities.rawValue, raw, "bit \(bit)")
        }
        // the C++ side masks with 0xFF; all of it arrives
        XCTAssertEqual(try parse(appItem(capabilities: 0xFF)).capabilities.rawValue, 0xFF)
        // the aliases of the SDK
        XCTAssertEqual(OCFPCapability.allowsAddingSubItems.rawValue, NSFileProviderItemCapabilities.allowsAddingSubItems.rawValue)
        XCTAssertEqual(OCFPCapability.allowsContentEnumerating.rawValue, NSFileProviderItemCapabilities.allowsContentEnumerating.rawValue)
        XCTAssertEqual(OCFPCapability.allowsExcludingFromSync.rawValue, NSFileProviderItemCapabilities.allowsExcludingFromSync.rawValue)
    }

    func testEveryContentPolicyOfTheAppPassesThrough() throws {
        let expected: [(Int, NSFileProviderContentPolicy)] = [
            (0, .inherited), (1, .downloadLazily), (2, .downloadLazilyAndEvictOnRemoteUpdate), (3, .downloadEagerlyAndKeepDownloaded),
        ]
        for (raw, policy) in expected {
            XCTAssertEqual(try parse(appItem(policy: raw)).contentPolicy, policy, "policy \(raw)")
        }
    }

    func testUnknownKeysAreIgnored() throws {
        let plain = try parse(appItem())
        let extended = NSMutableDictionary(dictionary: appItem())
        extended["futureKey"] = "from a newer app"
        extended["nested"] = ["a": [1, 2, 3]]
        extended["when"] = Date()

        let item = try parse(extended)

        XCTAssertEqual(item.itemIdentifier, plain.itemIdentifier)
        XCTAssertEqual(item.filename, plain.filename)
        XCTAssertEqual(item.capabilities, plain.capabilities)
        XCTAssertEqual(item.itemVersion, plain.itemVersion)
        XCTAssertEqual(item.documentSize, plain.documentSize)
    }

    func testDirectoryOfTheAppHasNoSizeWhateverTheAppSent() throws {
        // the app sends a size for directories too (the sum of the children)
        let item = try parse(appItem(name: "Photos", isDir: true, size: 987_654, capabilities: 0xFF))

        XCTAssertNil(item.documentSize)
        XCTAssertEqual(item.contentType, .folder)
    }

    // MARK: Whole round trips over a real XPC connection

    private var extensionUnderTest: FileProviderExtension!
    private var appConnection: NSXPCConnection?
    private var backend = MockBackend()

    /// The extension behind its real listener, an "app" dialled in as MacFileProviderHost does.
    private func startExtensionWithApp() async throws {
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: {}, terminate: { _ in })
        let directory = try makeTemporaryDirectory(self)
        let extensionUnderTest = FileProviderExtension(
            domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
            configuration: makeConfiguration(), backend: connection, temporaryDirectory: { directory }, terminate: { _ in })
        self.extensionUnderTest = extensionUnderTest
        addTeardownBlock { [weak self] in
            self?.appConnection?.invalidate()
            extensionUnderTest.invalidate()
        }
        var sources: [NSFileProviderServiceSource]?
        _ = extensionUnderTest.supportedServiceSources(for: .rootContainer) { result, _ in sources = result }
        let app = NSXPCConnection(listenerEndpoint: try XCTUnwrap(sources?.first).makeListenerEndpoint())
        app.exportedInterface = OCFPBackendInterface()
        app.exportedObject = backend
        app.remoteObjectInterface = OCFPExtensionInterface()
        app.resume()
        appConnection = app
        let pong = expectation(description: "ping replied")
        (app.remoteObjectProxy as! OCFPExtensionProtocol).ping { pong.fulfill() }
        await fulfillment(of: [pong], timeout: 2)
    }

    func testAppShapedItemsSurviveTheWireIntoEnumeratorAndItem() async throws {
        let nfd = "Ame\u{0301}lie.txt"
        let dictionaries: [NSDictionary] = [
            appItem(id: "a", name: nfd, size: Int64.max, mtime: 1_700_000_001, contentVersion: Data(), capabilities: 0xFF, shared: true, policy: 3, pinned: true),
            appItem(id: "b", name: "empty.bin", size: 0, mtime: 0),
            appItem(id: "dir", name: "Folder", isDir: true, size: 77, capabilities: 0x6D),
        ]
        backend.enumerateItems = { _, _, reply in reply(dictionaries as! [[AnyHashable: Any]], nil, nil) }
        backend.item = { _, reply in reply(dictionaries[0] as? [AnyHashable: Any], nil) }
        try await startExtensionWithApp()

        let enumerator = try extensionUnderTest.enumerator(for: .rootContainer, request: NSFileProviderRequest())
        let observer = EnumerationObserver(self)
        enumerator.enumerateItems(for: observer, startingAt: NSFileProviderPage(NSFileProviderPage.initialPageSortedByName as Data))
        await fulfillment(of: [observer.finished], timeout: 2)

        XCTAssertNil(observer.error)
        XCTAssertEqual(observer.items.map(\.itemIdentifier.rawValue), ["a", "b", "dir"])
        let first = try XCTUnwrap(observer.items.first)
        XCTAssertEqual(Array(first.filename.unicodeScalars), Array(nfd.unicodeScalars))
        XCTAssertEqual(first.documentSize??.int64Value, Int64.max)
        XCTAssertEqual(first.capabilities?.rawValue, 0xFF)
        XCTAssertEqual(first.itemVersion?.contentVersion, Data())
        XCTAssertEqual(first.itemVersion?.metadataVersion, Data("\"etag\":3".utf8))
        XCTAssertEqual(first.contentPolicy, .downloadEagerlyAndKeepDownloaded)
        XCTAssertEqual(observer.items[1].documentSize??.int64Value, 0)
        XCTAssertEqual(observer.items[1].contentModificationDate??.timeIntervalSince1970, 0)
        XCTAssertEqual(observer.items[2].contentType, .folder)

        let single: (NSFileProviderItem?, Error?) = await withCheckedContinuation { continuation in
            _ = extensionUnderTest.item(for: NSFileProviderItemIdentifier("a"), request: NSFileProviderRequest()) { continuation.resume(returning: ($0, $1)) }
        }
        XCTAssertNil(single.1)
        XCTAssertEqual(single.0?.itemIdentifier.rawValue, "a")
    }

    func testErrorsWithAnItemCrossTheWireWithTheItemsIdentifier() async throws {
        let existing = appItem(id: "existing-id", name: "Clash.txt")
        let kept = appItem(id: "kept-id", name: "Kept.txt")
        var error: NSError?
        backend.item = { identifier, reply in
            reply(nil, MockBackend.error(identifier == "collide" ? .filenameCollision : .deletionRejected, "from the app",
                                         item: (identifier == "collide" ? existing : kept) as? [AnyHashable: Any]))
        }
        try await startExtensionWithApp()

        for (request, code, expectedId) in [("collide", NSFileProviderError.Code.filenameCollision, "existing-id"),
                                            ("reject", NSFileProviderError.Code.deletionRejected, "kept-id")] {
            let result: (NSFileProviderItem?, Error?) = await withCheckedContinuation { continuation in
                _ = extensionUnderTest.item(for: NSFileProviderItemIdentifier(request), request: NSFileProviderRequest()) { continuation.resume(returning: ($0, $1)) }
            }
            error = result.1?.nsError
            XCTAssertNil(result.0)
            assertError(error, NSFileProviderErrorDomain, code.rawValue)
            XCTAssertEqual((error?.userInfo[NSFileProviderErrorItemKey] as? NSFileProviderItem)?.itemIdentifier.rawValue, expectedId, request)
            XCTAssertEqual(error?.localizedDescription, "from the app")
        }
    }

    func testErrorMappingOfAppErrorsGivesTheItemsIdentifierForBothItemCodes() throws {
        for (code, sdkCode) in [(OCFPErrorCode.filenameCollision, NSFileProviderError.Code.filenameCollision),
                                (OCFPErrorCode.deletionRejected, NSFileProviderError.Code.deletionRejected)] {
            let appError = NSError(domain: OCFPErrorDomain, code: code.rawValue, userInfo: [
                NSLocalizedDescriptionKey: "x", OCFPErrorItemKey: appItem(id: "id-\(code.rawValue)", name: "Ame\u{0301}.txt"),
            ])
            let mapped = ErrorMapping.fileProviderError(appError)

            assertError(mapped, NSFileProviderErrorDomain, sdkCode.rawValue)
            let item = try XCTUnwrap(mapped.nsError.userInfo[NSFileProviderErrorItemKey] as? NSFileProviderItem)
            XCTAssertEqual(item.itemIdentifier.rawValue, "id-\(code.rawValue)")
            XCTAssertEqual(Array(item.filename.unicodeScalars), Array("Ame\u{0301}.txt".unicodeScalars))
        }
    }

    // MARK: The XPC whitelists of OCFileProviderInterfaces.h

    func testReplyWhitelistsListThePropertyListClasses() {
        let interface = OCFPBackendInterface()
        let items = interface.classes(for: #selector(OCFPBackendProtocol.enumerateItems(inContainer:page:reply:)), argumentIndex: 0, ofReply: true)
        let changes = interface.classes(for: #selector(OCFPBackendProtocol.enumerateChanges(inContainer:fromAnchor:limit:reply:)), argumentIndex: 0, ofReply: true)
        let deleted = interface.classes(for: #selector(OCFPBackendProtocol.enumerateChanges(inContainer:fromAnchor:limit:reply:)), argumentIndex: 1, ofReply: true)

        for set in [items, changes] {
            for cls in [NSArray.self, NSDictionary.self, NSString.self, NSNumber.self, NSData.self] as [AnyClass] {
                XCTAssertTrue(set.contains(where: { $0 as AnyObject === cls }), "\(cls) is allowed in item pages")
            }
            XCTAssertFalse(set.contains(where: { $0 as AnyObject === NSDate.self }), "no dates: mtime is a number")
            XCTAssertFalse(set.contains(where: { $0 as AnyObject === NSURL.self }))
        }
        XCTAssertTrue(deleted.contains(where: { $0 as AnyObject === NSString.self }))
        XCTAssertFalse(deleted.contains(where: { $0 as AnyObject === NSDictionary.self }))
    }

    /// A bare loopback of OCFPBackendInterface: client side as the extension calls, listener side as the app exports.
    private func loopback(exporting exported: OCFPBackendProtocol) -> (NSXPCConnection, NSXPCListener, ListenerDelegate) {
        let delegate = ListenerDelegate(exported)
        let listener = NSXPCListener.anonymous()
        listener.delegate = delegate
        listener.resume()
        let client = NSXPCConnection(listenerEndpoint: listener.endpoint)
        client.remoteObjectInterface = OCFPBackendInterface()
        client.resume()
        // the listener's delegate is weak: keep both for the test's duration
        addTeardownBlock {
            client.invalidate()
            listener.invalidate()
            withExtendedLifetime(delegate) {}
        }
        return (client, listener, delegate)
    }

    final class ListenerDelegate: NSObject, NSXPCListenerDelegate {
        let exported: OCFPBackendProtocol
        init(_ exported: OCFPBackendProtocol) { self.exported = exported }

        func listener(_ listener: NSXPCListener, shouldAcceptNewConnection connection: NSXPCConnection) -> Bool {
            connection.exportedInterface = OCFPBackendInterface()
            connection.exportedObject = exported
            connection.resume()
            return true
        }
    }

    func testIdentifierArraysCrossTheWireInBothDirections() async throws {
        let received = expectation(description: "materialised and action arrived")
        received.expectedFulfillmentCount = 2
        final class Recorder: NSObject, OCFPBackendProtocol, @unchecked Sendable {
            let lock = NSLock()
            var materialised: [String] = []
            var acted: [String] = []
            var onArrival: () -> Void = {}
            func materializedItemsChanged(_ identifiers: [String], isLastBatch: Bool, reply: @escaping () -> Void) {
                lock.withLock { materialised = identifiers }
                reply()
                onArrival()
            }
            func performAction(withIdentifier actionIdentifier: String, onItemsWithIdentifiers itemIdentifiers: [String], reply: @escaping (Error?) -> Void) {
                lock.withLock { acted = itemIdentifiers }
                reply(nil)
                onArrival()
            }
            func enumerateChanges(inContainer containerIdentifier: String, fromAnchor anchor: Data, limit: Int,
                                  reply: @escaping ([[AnyHashable: Any]]?, [String]?, Data?, Bool, Error?) -> Void) {
                reply([[OCFPItemIdKey: "u"]], ["gone-1", "gone-2"], Data("n".utf8), false, nil)
            }
            func hello(withProtocolVersion protocolVersion: Int, domainIdentifier: String, reply: @escaping (Bool, Int, String?, Error?) -> Void) {}
            func item(forIdentifier identifier: String, reply: @escaping ([AnyHashable: Any]?, Error?) -> Void) {}
            func enumerateItems(inContainer containerIdentifier: String, page: Data?, reply: @escaping ([[AnyHashable: Any]]?, Data?, Error?) -> Void) {}
            func currentSyncAnchor(forContainer containerIdentifier: String, reply: @escaping (Data?, Error?) -> Void) {}
            func fetchContents(forIdentifier identifier: String, requestedVersion: Data?, destination: FileHandle, transferId: String,
                               reply: @escaping ([AnyHashable: Any]?, Error?) -> Void) {}
            func createItem(fromTemplate itemTemplate: [AnyHashable: Any], fields: UInt, contents: FileHandle?, options: UInt, transferId: String,
                            reply: @escaping ([AnyHashable: Any]?, UInt, Bool, Error?) -> Void) {}
            func modifyItem(_ item: [AnyHashable: Any], baseVersion: [AnyHashable: Any], changedFields: UInt, contents: FileHandle?, options: UInt,
                            transferId: String, reply: @escaping ([AnyHashable: Any]?, UInt, Bool, Error?) -> Void) {}
            func deleteItem(withIdentifier identifier: String, baseVersion: [AnyHashable: Any], options: UInt, reply: @escaping (Error?) -> Void) {}
            func cancelTransfer(_ transferId: String) {}
        }
        let recorder = Recorder()
        recorder.onArrival = { received.fulfill() }
        let (client, listener, delegate) = loopback(exporting: recorder)
        defer { withExtendedLifetime((listener, delegate)) {} }
        let proxy = client.remoteObjectProxyWithErrorHandler { XCTFail("xpc error \($0)") } as! OCFPBackendProtocol

        proxy.materializedItemsChanged(["m1", "m2", "m3"], isLastBatch: true) {}
        proxy.performAction(withIdentifier: "act", onItemsWithIdentifiers: ["p1", "p2"]) { _ in }
        await fulfillment(of: [received], timeout: 2)
        XCTAssertEqual(recorder.lock.withLock { recorder.materialised }, ["m1", "m2", "m3"])
        XCTAssertEqual(recorder.lock.withLock { recorder.acted }, ["p1", "p2"])

        let changes = expectation(description: "changes")
        proxy.enumerateChanges(inContainer: "c", fromAnchor: Data(), limit: 5) { updated, deleted, anchor, _, error in
            XCTAssertNil(error)
            XCTAssertEqual(updated?.count, 1)
            XCTAssertEqual(deleted, ["gone-1", "gone-2"])
            XCTAssertEqual(anchor, Data("n".utf8))
            changes.fulfill()
        }
        await fulfillment(of: [changes], timeout: 2)
    }

    func testAClassOutsideTheWhitelistDoesNotReachTheExtension() async throws {
        // an item dictionary with an NSDate: not a property-list type the contract allows
        backend.enumerateItems = { _, _, reply in
            var dictionary = MockBackend.file("dated")
            dictionary["when"] = Date()
            reply([dictionary], nil, nil)
        }
        try await startExtensionWithApp()

        let enumerator = try extensionUnderTest.enumerator(for: .rootContainer, request: NSFileProviderRequest())
        let observer = EnumerationObserver(self)
        enumerator.enumerateItems(for: observer, startingAt: NSFileProviderPage(NSFileProviderPage.initialPageSortedByName as Data))
        await fulfillment(of: [observer.finished], timeout: 3)

        XCTAssertTrue(observer.items.isEmpty, "a reply with a disallowed class is not decoded")
        XCTAssertNotNil(observer.error, "and the request fails instead of hanging")
    }
}
