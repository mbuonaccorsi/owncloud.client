// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

// This bundle compiles the extension's sources itself (no host app), so their
// types are used directly, without an import.

/// A scriptable OCFPBackendProtocol: records every call; each method answers
/// through its handler, which a test may replace (also to hold the reply).
final class MockBackend: NSObject, OCFPBackendProtocol, @unchecked Sendable {
    private let lock = NSLock()
    private var _calls: [String] = []
    private var _helloArguments: [(Int, String)] = []
    private var _cancelledTransfers: [String] = []
    private var _actions: [(String, [String])] = []
    private var _materializedBatches: [([String], Bool)] = []

    var calls: [String] { lock.withLock { _calls } }
    var helloArguments: [(Int, String)] { lock.withLock { _helloArguments } }
    var cancelledTransfers: [String] { lock.withLock { _cancelledTransfers } }
    /// The arguments of every performAction.
    var actions: [(identifier: String, items: [String])] { lock.withLock { _actions } }
    /// The arguments of every materializedItemsChanged.
    var materializedBatches: [(identifiers: [String], isLast: Bool)] { lock.withLock { _materializedBatches } }
    var helloCount: Int { calls.filter { $0 == "hello" }.count }

    /// Called after a call was recorded (any thread).
    var onCall: ((String) -> Void)?

    var hello: (Int, String, @escaping (Bool, Int, String?, Error?) -> Void) -> Void = { _, _, reply in reply(true, myProtocolVersion, "1.0-test", nil) }
    var item: (String, @escaping ([AnyHashable: Any]?, Error?) -> Void) -> Void = { identifier, reply in
        reply(MockBackend.file(identifier), nil)
    }
    var enumerateItems: (String, Data?, @escaping ([[AnyHashable: Any]]?, Data?, Error?) -> Void) -> Void = { _, _, reply in reply([], nil, nil) }
    var currentSyncAnchor: (String, @escaping (Data?, Error?) -> Void) -> Void = { _, reply in reply(Data("anchor".utf8), nil) }
    var enumerateChanges: (String, Data, Int, @escaping ([[AnyHashable: Any]]?, [String]?, Data?, Bool, Error?) -> Void) -> Void = { _, anchor, _, reply in
        reply([], [], anchor, false, nil)
    }
    var fetchContents: (String, Data?, FileHandle, String, @escaping ([AnyHashable: Any]?, Error?) -> Void) -> Void = { identifier, _, handle, _, reply in
        try? handle.write(contentsOf: Data("contents".utf8))
        reply(MockBackend.file(identifier, size: 8), nil)
    }
    /// Default: the server's new item, named as the template.
    var createItem: ([AnyHashable: Any], UInt, FileHandle?, UInt, String, @escaping ([AnyHashable: Any]?, UInt, Bool, Error?) -> Void) -> Void = {
        template, _, _, _, _, reply in
        reply(MockBackend.file("server-id", name: template[OCFPItemFilenameKey] as? String), 0, false, nil)
    }
    /// Default: the item as it is now on the server.
    var modifyItem: ([AnyHashable: Any], [AnyHashable: Any], UInt, FileHandle?, UInt, String,
                     @escaping ([AnyHashable: Any]?, UInt, Bool, Error?) -> Void) -> Void = { item, _, _, _, _, _, reply in
        reply(MockBackend.file(item[OCFPItemIdKey] as? String ?? "?"), 0, false, nil)
    }
    var deleteItem: (String, [AnyHashable: Any], UInt, @escaping (Error?) -> Void) -> Void = { _, _, _, reply in reply(nil) }
    /// Default: done.
    var performAction: (String, [String], @escaping (Error?) -> Void) -> Void = { _, _, reply in reply(nil) }
    /// Default: received.
    var materializedItemsChanged: ([String], Bool, @escaping () -> Void) -> Void = { _, _, reply in reply() }

    private func record(_ call: String) {
        lock.withLock { _calls.append(call) }
        onCall?(call)
    }

    /// An item dictionary of a file in the root container.
    static func file(_ identifier: String, name: String? = nil, size: Int64 = 3, parent: String = OCFPRootContainerId) -> [AnyHashable: Any] {
        [
            OCFPItemIdKey: identifier,
            OCFPItemParentIdKey: parent,
            OCFPItemFilenameKey: name ?? "\(identifier).txt",
            OCFPItemIsDirKey: false,
            OCFPItemSizeKey: NSNumber(value: size),
            OCFPItemMtimeKey: NSNumber(value: 1_700_000_000),
            OCFPItemContentVersionKey: Data("c-\(identifier)".utf8),
            OCFPItemMetadataVersionKey: Data("m-\(identifier)".utf8),
            OCFPItemCapabilitiesKey: NSNumber(value: OCFPCapability.allowsReading.rawValue | OCFPCapability.allowsEvicting.rawValue),
            OCFPItemSharedKey: false,
            OCFPItemContentPolicyKey: NSNumber(value: OCFPContentPolicy.inherited.rawValue),
            OCFPItemPinnedKey: false,
        ]
    }

    static func error(_ code: OCFPErrorCode, _ message: String = "from the backend", item: [AnyHashable: Any]? = nil) -> NSError {
        var userInfo: [String: Any] = [NSLocalizedDescriptionKey: message]
        if let item {
            userInfo[OCFPErrorItemKey] = item
        }
        return NSError(domain: OCFPErrorDomain, code: code.rawValue, userInfo: userInfo)
    }

    // MARK: OCFPBackendProtocol

    func hello(withProtocolVersion protocolVersion: Int, domainIdentifier: String, reply: @escaping (Bool, Int, String?, Error?) -> Void) {
        lock.withLock { _helloArguments.append((protocolVersion, domainIdentifier)) }
        record("hello")
        hello(protocolVersion, domainIdentifier, reply)
    }

    func item(forIdentifier identifier: String, reply: @escaping ([AnyHashable: Any]?, Error?) -> Void) {
        record("item")
        item(identifier, reply)
    }

    func enumerateItems(inContainer containerIdentifier: String, page: Data?, reply: @escaping ([[AnyHashable: Any]]?, Data?, Error?) -> Void) {
        record("enumerateItems")
        enumerateItems(containerIdentifier, page, reply)
    }

    func currentSyncAnchor(forContainer containerIdentifier: String, reply: @escaping (Data?, Error?) -> Void) {
        record("currentSyncAnchor")
        currentSyncAnchor(containerIdentifier, reply)
    }

    func enumerateChanges(inContainer containerIdentifier: String, fromAnchor anchor: Data, limit: Int,
                          reply: @escaping ([[AnyHashable: Any]]?, [String]?, Data?, Bool, Error?) -> Void) {
        record("enumerateChanges")
        enumerateChanges(containerIdentifier, anchor, limit, reply)
    }

    func fetchContents(forIdentifier identifier: String, requestedVersion: Data?, destination: FileHandle, transferId: String,
                       reply: @escaping ([AnyHashable: Any]?, Error?) -> Void) {
        record("fetchContents")
        fetchContents(identifier, requestedVersion, destination, transferId, reply)
    }

    func createItem(fromTemplate itemTemplate: [AnyHashable: Any], fields: UInt, contents: FileHandle?, options: UInt, transferId: String,
                    reply: @escaping ([AnyHashable: Any]?, UInt, Bool, Error?) -> Void) {
        record("createItem")
        createItem(itemTemplate, fields, contents, options, transferId, reply)
    }

    func modifyItem(_ item: [AnyHashable: Any], baseVersion: [AnyHashable: Any], changedFields: UInt, contents: FileHandle?, options: UInt,
                    transferId: String, reply: @escaping ([AnyHashable: Any]?, UInt, Bool, Error?) -> Void) {
        record("modifyItem")
        modifyItem(item, baseVersion, changedFields, contents, options, transferId, reply)
    }

    func deleteItem(withIdentifier identifier: String, baseVersion: [AnyHashable: Any], options: UInt, reply: @escaping (Error?) -> Void) {
        record("deleteItem")
        deleteItem(identifier, baseVersion, options, reply)
    }

    func cancelTransfer(_ transferId: String) {
        lock.withLock { _cancelledTransfers.append(transferId) }
        record("cancelTransfer")
    }

    func materializedItemsChanged(_ identifiers: [String], isLastBatch: Bool, reply: @escaping () -> Void) {
        lock.withLock { _materializedBatches.append((identifiers, isLastBatch)) }
        record("materializedItemsChanged")
        materializedItemsChanged(identifiers, isLastBatch, reply)
    }

    func performAction(withIdentifier actionIdentifier: String, onItemsWithIdentifiers itemIdentifiers: [String], reply: @escaping (Error?) -> Void) {
        lock.withLock { _actions.append((actionIdentifier, itemIdentifiers)) }
        record("performAction")
        performAction(actionIdentifier, itemIdentifiers, reply)
    }
}

/// A connection without XPC: hands out the mock backend as the proxy.
final class MockChannel: BackendChannel, @unchecked Sendable {
    let backend: MockBackend
    private let lock = NSLock()
    private var _invalidated = false
    private var errorHandlers: [(Error) -> Void] = []

    init(backend: MockBackend) {
        self.backend = backend
    }

    var isInvalidated: Bool { lock.withLock { _invalidated } }

    func backendProxy(errorHandler: @escaping (Error) -> Void) -> OCFPBackendProtocol? {
        lock.withLock { errorHandlers.append(errorHandler) }
        return backend
    }

    func invalidate() {
        lock.withLock { _invalidated = true }
    }

    /// As NSXPCConnection does when a message fails: every proxy's error handler is called.
    func failProxies(with error: Error) {
        let handlers = lock.withLock { errorHandlers }
        handlers.forEach { $0(error) }
    }
}

/// Counts the bell's rings.
final class Bell: @unchecked Sendable {
    private let lock = NSLock()
    private var _rings = 0

    var rings: Int { lock.withLock { _rings } }

    var ring: @Sendable () -> Void {
        { [self] in
            lock.withLock { _rings += 1 }
        }
    }
}

/// The extension's protocol version, as the app replies it in hello.
let myProtocolVersion = Int(OCFP_PROTOCOL_VERSION)

/// Records what BackendConnection's terminate was asked (exit in production).
final class Terminations: @unchecked Sendable {
    private let lock = NSLock()
    private var _reasons: [String] = []

    var reasons: [String] { lock.withLock { _reasons } }

    var terminate: @Sendable (String) -> Void {
        { [self] reason in
            lock.withLock { _reasons.append(reason) }
        }
    }
}

/// Short waits for tests: 10 rings' worth of the production ratio.
let fastTiming = BackendConnection.Timing(waitTimeout: .milliseconds(500), bellInterval: .milliseconds(100))

let testDomainIdentifier = "1F2E3D4C-0000-4000-8000-00000000ABCD"

/// A BackendConnection over a mock channel; greeted: waits until the backend answered hello.
/// terminate: by default a test failure (no test greets with another protocol version unless it says so).
func makeConnectedBackend(_ backend: MockBackend = MockBackend(), timing: BackendConnection.Timing = fastTiming, greeted: Bool = true,
                          terminate: @escaping @Sendable (String) -> Void = { XCTFail("terminated: \($0)") })
    async -> (connection: BackendConnection, link: BackendLink, channel: MockChannel, bell: Bell) {
    let bell = Bell()
    let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: timing, ring: bell.ring, terminate: terminate)
    let channel = MockChannel(backend: backend)
    let link = BackendLink(channel: channel)
    await connection.attach(link)
    if greeted {
        let connected = await waitUntil { await connection.isConnected }
        XCTAssertTrue(connected, "the mock backend answered hello")
    }
    return (connection, link, channel, bell)
}

func makeConfiguration(team: String = "") -> ExtensionConfiguration {
    ExtensionConfiguration(extensionBundleIdentifier: "com.example.client.FileProviderExt",
                           appBundleIdentifier: "com.example.client",
                           teamIdentifier: team,
                           documentGroup: "TEAMID.com.example.client")
}

/// A fresh, empty directory, removed when the test ends.
func makeTemporaryDirectory(_ testCase: XCTestCase) throws -> URL {
    let directory = FileManager.default.temporaryDirectory.appendingPathComponent("FileProviderExtTests-\(UUID().uuidString)", isDirectory: true)
    try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
    testCase.addTeardownBlock {
        try? FileManager.default.removeItem(at: directory)
    }
    return directory
}

/// Polls condition until it holds or timeout passes.
func waitUntil(timeout: TimeInterval = 2, _ condition: () async -> Bool) async -> Bool {
    let deadline = Date().addingTimeInterval(timeout)
    while Date() < deadline {
        if await condition() {
            return true
        }
        try? await Task.sleep(for: .milliseconds(10))
    }
    return await condition()
}

extension Error {
    var nsError: NSError { self as NSError }
}

func assertError(_ error: Error?, _ domain: String, _ code: Int, file: StaticString = #filePath, line: UInt = #line) {
    XCTAssertEqual(error?.nsError.domain, domain, "domain of \(String(describing: error))", file: file, line: line)
    XCTAssertEqual(error?.nsError.code, code, "code of \(String(describing: error))", file: file, line: line)
}

func assertServerUnreachable(_ error: Error?, file: StaticString = #filePath, line: UInt = #line) {
    assertError(error, NSFileProviderErrorDomain, NSFileProviderError.Code.serverUnreachable.rawValue, file: file, line: line)
}
