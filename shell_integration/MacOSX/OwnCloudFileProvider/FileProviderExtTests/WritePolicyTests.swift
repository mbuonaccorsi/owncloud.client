// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import UniformTypeIdentifiers
import XCTest

// Pins the write path's policy over its whole input space, so that an edit of Transfers.swift,
// ErrorMapping.swift or Extension.swift cannot change what is sent, excluded or failed without a test
// naming the cell. The expectations are written down here from the review rulings (the commit messages of
// d002ae099, 2999091df, 38ed052e2 and the docs of Shared/OCFileProviderKeys.h), not computed from the
// implementation; the one place the rule is a formula (policy(...)) is the ruling itself.

/// What one createItem / modifyItem did.
private enum Outcome: Equatable, CustomStringConvertible {
    /// Failed locally with excludedFromSync; the app heard nothing.
    case excluded
    /// Failed locally with cannotSynchronize (the contents cannot be opened); the app heard nothing.
    case unreadable
    /// Reached the app with a read handle on the contents.
    case sentWithHandle
    /// Reached the app without a handle.
    case sentWithoutHandle

    var description: String {
        switch self {
        case .excluded: "excludedFromSync"
        case .unreadable: "cannotSynchronize (unreadable contents)"
        case .sentWithHandle: "sent with handle"
        case .sentWithoutHandle: "sent without handle"
        }
    }
}

private enum Operation: String, CaseIterable {
    case create, modify
}

private struct TemplateKind {
    let name: String
    /// nil: an item that declares no type at all.
    let type: UTType?

    var isFolderLike: Bool { type.map { $0.conforms(to: .folder) || $0.conforms(to: .directory) } ?? false }
    var isPackage: Bool { type?.conforms(to: .package) ?? false }
    var isLink: Bool { type?.conforms(to: .symbolicLink) ?? false }

    func item(identifier: String) -> NSFileProviderItem {
        guard let type else {
            return BareItem()
        }
        return SystemItem(identifier: identifier, filename: "Subject", contentType: type, size: type.conforms(to: .directory) ? nil : 12)
    }
}

private enum URLKind: String, CaseIterable {
    case none, regularFile, directory, symlink, fifo, missing
}

final class WritePolicyMatrixTests: XCTestCase {
    private let kinds: [TemplateKind] = [
        TemplateKind(name: "file", type: .plainText),
        TemplateKind(name: "folder", type: .folder),
        TemplateKind(name: "directory", type: .directory),
        TemplateKind(name: "package", type: .rtfd),
        TemplateKind(name: "symlink", type: .symbolicLink),
        TemplateKind(name: "alias", type: .aliasFile),
        // a type nothing knows: the system's dynamic type for an unregistered extension
        TemplateKind(name: "unknown", type: UTType(filenameExtension: "zzqx-no-such-type")),
        TemplateKind(name: "no type", type: nil),
    ]

    private struct Files {
        let regularFile: URL
        let directory: URL
        let symlink: URL
        let fifo: URL
        let missing: URL

        func url(_ kind: URLKind) -> URL? {
            switch kind {
            case .none: nil
            case .regularFile: regularFile
            case .directory: directory
            case .symlink: symlink
            case .fifo: fifo
            case .missing: missing
            }
        }
    }

    private func makeFiles() throws -> Files {
        let root = try makeTemporaryDirectory(self)
        let regular = root.appendingPathComponent("regular")
        try Data("bytes".utf8).write(to: regular)
        let directory = root.appendingPathComponent("directory", isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: false)
        let symlink = root.appendingPathComponent("symlink")
        try FileManager.default.createSymbolicLink(at: symlink, withDestinationURL: regular)
        let fifo = root.appendingPathComponent("fifo")
        XCTAssertEqual(mkfifo(fifo.path, 0o600), 0)
        return Files(regularFile: regular, directory: directory, symlink: symlink, fifo: fifo, missing: root.appendingPathComponent("missing"))
    }

    /// The ruling, as a formula over the cell.
    ///
    /// - A package or a symbolic link described by a createItem template is excluded; for modifyItem only a
    ///   link is (an item of a server directory is always a folder, so a package type there is no package).
    /// - Contents (the field is set and a URL is given) that are not a regular file (directory, link, pipe) are
    ///   excluded for every template type; unreadable contents fail with cannotSynchronize.
    /// - Otherwise the call is sent, with a handle exactly when there are contents.
    private func policy(_ operation: Operation, _ kind: TemplateKind, _ url: URLKind, withContentsField: Bool) -> Outcome {
        if kind.isLink || (operation == .create && kind.isPackage) {
            return .excluded
        }
        guard withContentsField, url != .none else {
            return .sentWithoutHandle
        }
        switch url {
        case .none: return .sentWithoutHandle
        case .regularFile: return .sentWithHandle
        case .directory, .symlink, .fifo: return .excluded
        case .missing: return .unreadable
        }
    }

    private func makeExtension(_ backend: MockBackend) async throws -> FileProviderExtension {
        let connection = await makeConnectedBackend(backend).connection
        let directory = try makeTemporaryDirectory(self)
        let ext = FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                        configuration: makeConfiguration(), backend: connection,
                                        temporaryDirectory: { directory }, terminate: { _ in XCTFail("terminated") })
        addTeardownBlock { ext.invalidate() }
        return ext
    }

    /// What the mock app saw of the one call of a cell.
    private final class Seen: @unchecked Sendable {
        var called = false
        var handle: FileHandle?
        /// The item the app replies with; nil: neither item nor error.
        var replyItem = true
    }

    private func arm(_ backend: MockBackend, _ seen: Seen) {
        backend.createItem = { template, _, handle, _, _, reply in
            seen.called = true
            seen.handle = handle
            reply(seen.replyItem ? MockBackend.file("server-id", name: template[OCFPItemFilenameKey] as? String) : nil, 0, false, nil)
        }
        backend.modifyItem = { item, _, _, handle, _, _, reply in
            seen.called = true
            seen.handle = handle
            reply(seen.replyItem ? MockBackend.file(item[OCFPItemIdKey] as? String ?? "?") : nil, 0, false, nil)
        }
    }

    private func run(_ ext: FileProviderExtension, _ operation: Operation, _ item: NSFileProviderItem, fields: NSFileProviderItemFields,
                     contents: URL?, mayAlreadyExist: Bool) async -> WriteResult {
        let result = WriteResult(self, "\(operation)")
        switch operation {
        case .create:
            _ = ext.createItem(basedOn: item, fields: fields, contents: contents, options: mayAlreadyExist ? [.mayAlreadyExist] : [],
                               request: NSFileProviderRequest(), completionHandler: result.complete)
        case .modify:
            _ = ext.modifyItem(item, baseVersion: NSFileProviderItemVersion(contentVersion: Data("c".utf8), metadataVersion: Data("m".utf8)),
                               changedFields: fields, contents: contents, options: mayAlreadyExist ? [.mayAlreadyExist] : [],
                               request: NSFileProviderRequest(), completionHandler: result.complete)
        }
        await fulfillment(of: [result.done], timeout: 2)
        return result
    }

    /// Every (operation x template type x contents URL x .contents field x mayAlreadyExist x reply) cell.
    func testTheWholePolicyMatrix() async throws {
        let backend = MockBackend()
        let seen = Seen()
        arm(backend, seen)
        let ext = try await makeExtension(backend)
        let files = try makeFiles()
        var cells = 0

        for operation in Operation.allCases {
            for kind in kinds {
                for urlKind in URLKind.allCases {
                    for withContentsField in [false, true] {
                        for mayAlreadyExist in [false, true] {
                            for replyItem in [true, false] {
                                cells += 1
                                let cell = "\(operation.rawValue) \(kind.name) url=\(urlKind.rawValue) .contents=\(withContentsField) "
                                    + "mayAlreadyExist=\(mayAlreadyExist) replyItem=\(replyItem)"
                                seen.called = false
                                seen.handle = nil
                                seen.replyItem = replyItem
                                // a fresh modify item has the identifier of a server item, a template a placeholder's
                                let item = kind.item(identifier: operation == .create ? "NSFileProviderPlaceholder-1" : "doc")

                                let result = await run(ext, operation, item, fields: withContentsField ? [.filename, .contents] : [.filename],
                                                       contents: files.url(urlKind), mayAlreadyExist: mayAlreadyExist)

                                let expected = policy(operation, kind, urlKind, withContentsField: withContentsField)
                                let outcome: Outcome
                                switch (seen.called, seen.handle != nil) {
                                case (false, _):
                                    outcome = result.error?.nsError.code == NSFileProviderError.Code.excludedFromSync.rawValue ? .excluded : .unreadable
                                case (true, true): outcome = .sentWithHandle
                                case (true, false): outcome = .sentWithoutHandle
                                }
                                XCTAssertEqual(outcome, expected, cell)

                                switch expected {
                                case .excluded:
                                    XCTAssertNil(result.item, cell)
                                    assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.excludedFromSync.rawValue)
                                case .unreadable:
                                    XCTAssertNil(result.item, cell)
                                    assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)
                                case .sentWithHandle, .sentWithoutHandle:
                                    if replyItem {
                                        XCTAssertNil(result.error, cell)
                                        XCTAssertNotNil(result.item, cell)
                                    } else if operation == .create, mayAlreadyExist, !kind.isFolderLike, urlKind == .none {
                                        // not matched: no item and no error, only for a file the system found without any URL
                                        XCTAssertNil(result.error, cell)
                                        XCTAssertNil(result.item, cell)
                                    } else {
                                        // else the system would delete what it has locally
                                        XCTAssertNil(result.item, cell)
                                        assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)
                                    }
                                }
                                XCTAssertNil(try? seen.handle?.offset(), "the handle is closed: \(cell)")
                            }
                        }
                    }
                }
            }
        }
        XCTAssertEqual(cells, 2 * 8 * 6 * 2 * 2 * 2)
        XCTAssertTrue(ext.transfers.activeTransferIds.isEmpty)
    }

    /// What the app is sent is the system's raw values, whatever bits they carry.
    func testUnknownFieldAndOptionBitsAreForwardedRaw() async throws {
        let backend = MockBackend()
        var createdWith: (UInt, UInt)?
        var modifiedWith: (UInt, UInt)?
        backend.createItem = { template, fields, _, options, _, reply in
            createdWith = (fields, options)
            reply(MockBackend.file("server-id"), 0, false, nil)
        }
        backend.modifyItem = { item, _, fields, _, options, _, reply in
            modifiedWith = (fields, options)
            reply(MockBackend.file("doc"), 0, false, nil)
        }
        var deletedWith: UInt?
        backend.deleteItem = { _, _, options, reply in
            deletedWith = options
            reply(nil)
        }
        let ext = try await makeExtension(backend)
        let fields = NSFileProviderItemFields(rawValue: 0xF000_00FF)
        let options = UInt(0xA5A5)

        let created = WriteResult(self, "create")
        _ = ext.createItem(basedOn: SystemItem(), fields: fields, contents: nil, options: NSFileProviderCreateItemOptions(rawValue: options),
                           request: NSFileProviderRequest(), completionHandler: created.complete)
        await fulfillment(of: [created.done], timeout: 2)
        let modified = WriteResult(self, "modify")
        _ = ext.modifyItem(SystemItem(identifier: "doc"), baseVersion: NSFileProviderItemVersion(contentVersion: Data(), metadataVersion: Data()),
                           changedFields: fields, contents: nil, options: NSFileProviderModifyItemOptions(rawValue: options),
                           request: NSFileProviderRequest(), completionHandler: modified.complete)
        await fulfillment(of: [modified.done], timeout: 2)

        XCTAssertNil(created.error)
        XCTAssertNil(modified.error)
        XCTAssertEqual(createdWith?.0, fields.rawValue)
        XCTAssertEqual(createdWith?.1, options)
        XCTAssertEqual(modifiedWith?.0, fields.rawValue)
        XCTAssertEqual(modifiedWith?.1, options)

        for raw: UInt in [0, NSFileProviderDeleteItemOptions.recursive.rawValue, 0xFF, UInt.max] {
            deletedWith = nil
            let error: Error? = await withCheckedContinuation { continuation in
                _ = ext.deleteItem(identifier: NSFileProviderItemIdentifier("folder-id"),
                                   baseVersion: NSFileProviderItemVersion(contentVersion: Data(), metadataVersion: Data()),
                                   options: NSFileProviderDeleteItemOptions(rawValue: raw), request: NSFileProviderRequest()) { continuation.resume(returning: $0) }
            }
            XCTAssertNil(error)
            XCTAssertEqual(deletedWith, raw, "delete options \(raw) forwarded raw")
        }
    }

    /// Only modifies of nothing but the discarded fields are answered locally, whatever else is passed.
    func testOnlyAllDiscardedFieldsAreAnsweredLocally() async throws {
        let backend = MockBackend()
        let ext = try await makeExtension(backend)
        let discarded: [NSFileProviderItemFields] = [.lastUsedDate, .tagData, .favoriteRank, .creationDate, .fileSystemFlags, .extendedAttributes,
                                                     .typeAndCreator]
        let sent: [NSFileProviderItemFields] = [.contents, .filename, .parentItemIdentifier, .contentModificationDate]

        for field in discarded {
            let local = await modifyResult(ext, field)
            XCTAssertNil(local.error, "\(field.rawValue)")
            XCTAssertEqual(local.item?.itemIdentifier.rawValue, "doc")
        }
        XCTAssertEqual(backend.calls.filter { $0 == "modifyItem" }.count, 0, "answered locally")
        XCTAssertEqual(backend.calls.filter { $0 == "item" }.count, discarded.count, "from the app's item")

        for field in sent {
            _ = await modifyResult(ext, field)
            _ = await modifyResult(ext, [field, .tagData])
        }
        XCTAssertEqual(backend.calls.filter { $0 == "modifyItem" }.count, sent.count * 2, "any real field makes it a modify at the app")
    }

    private func modifyResult(_ ext: FileProviderExtension, _ fields: NSFileProviderItemFields) async -> WriteResult {
        let result = WriteResult(self, "modify")
        _ = ext.modifyItem(SystemItem(identifier: "doc"), baseVersion: NSFileProviderItemVersion(contentVersion: Data(), metadataVersion: Data()),
                           changedFields: fields, contents: nil, options: [], request: NSFileProviderRequest(), completionHandler: result.complete)
        await fulfillment(of: [result.done], timeout: 2)
        return result
    }
}

/// Every error code of the app, as each write call reports it to the system, over a real NSXPCConnection.
final class WriteErrorsOverXPCTests: XCTestCase {
    private var extensionUnderTest: FileProviderExtension!
    private var backend: MockBackend!
    private var appConnection: NSXPCConnection?

    override func setUp() async throws {
        backend = MockBackend()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: {}, terminate: { XCTFail("terminated: \($0)") })
        let directory = try makeTemporaryDirectory(self)
        extensionUnderTest = FileProviderExtension(
            domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
            configuration: makeConfiguration(), backend: connection, temporaryDirectory: { directory }, terminate: { _ in })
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

    override func tearDown() async throws {
        appConnection?.invalidate()
        extensionUnderTest.invalidate()
        extensionUnderTest = nil
    }

    private enum Call: String, CaseIterable {
        case create, renameItem, moveItem, editContents, delete
    }

    private enum Missing: CaseIterable {
        case absent, named, empty
    }

    private struct Expected: Equatable, CustomStringConvertible {
        let domain: String
        let code: Int
        /// NSFileProviderErrorNonExistentItemIdentifierKey
        let missing: String?

        var description: String { "\(domain) \(code) missing=\(missing ?? "-")" }
    }

    private static func provider(_ code: NSFileProviderError.Code, missing: String? = nil) -> Expected {
        Expected(domain: NSFileProviderErrorDomain, code: code.rawValue, missing: missing)
    }

    private static func cocoa(_ code: CocoaError.Code) -> Expected {
        Expected(domain: NSCocoaErrorDomain, code: code.rawValue, missing: nil)
    }

    /// nil: success.
    private func expected(_ code: Int, _ call: Call, _ missing: Missing, failOnConflict: Bool) -> Expected? {
        switch OCFPErrorCode(rawValue: code) {
        case .noSuchItem:
            // deleting what the app does not know is done, whatever the app names
            if call == .delete {
                return nil
            }
            if missing == .named {
                return Self.provider(.noSuchItem, missing: "tombstoned")
            }
            // the app names none (or an empty one): create misses the parent, a move the new parent, else the item
            switch call {
            case .create: return Self.provider(.noSuchItem, missing: "parent-id")
            case .moveItem: return Self.provider(.noSuchItem, missing: "new-parent-id")
            default: return Self.provider(.noSuchItem, missing: "doc")
            }
        case .serverUnreachable: return Self.provider(.serverUnreachable)
        case .notAuthenticated: return Self.provider(.notAuthenticated)
        case .syncAnchorExpired: return Self.provider(.syncAnchorExpired)
        case .pageExpired: return Self.provider(.pageExpired)
        case .filenameCollision: return Self.provider(.filenameCollision)
        case .insufficientQuota: return Self.provider(.insufficientQuota)
        case .cannotSynchronize: return Self.provider(.cannotSynchronize)
        case .excludedFromSync: return Self.provider(.excludedFromSync)
        case .deletionRejected: return Self.provider(.deletionRejected)
        case .versionConflict:
            if failOnConflict, #available(macOS 26.0, *) {
                return Self.provider(.localVersionConflictingWithServer)
            }
            return Self.provider(.cannotSynchronize)
        case .notPermitted: return Self.cocoa(.fileWriteNoPermission)
        case .unsupported: return Self.cocoa(.featureUnsupported)
        case .cancelled: return Self.cocoa(.userCancelled)
        case .directoryNotEmpty: return Self.provider(.directoryNotEmpty)
        default: return Self.provider(.cannotSynchronize)
        }
    }

    private func appError(_ code: Int, _ missing: Missing) -> NSError {
        var userInfo: [String: Any] = [NSLocalizedDescriptionKey: "app says \(code)"]
        switch missing {
        case .absent: break
        case .named: userInfo[OCFPErrorMissingIdentifierKey] = "tombstoned"
        case .empty: userInfo[OCFPErrorMissingIdentifierKey] = ""
        }
        return NSError(domain: OCFPErrorDomain, code: code, userInfo: userInfo)
    }

    private func perform(_ call: Call, failOnConflict: Bool, contents: URL) async -> (item: NSFileProviderItem?, error: Error?) {
        let version = NSFileProviderItemVersion(contentVersion: Data("c".utf8), metadataVersion: Data("m".utf8))
        let item = SystemItem(identifier: "doc", parent: "new-parent-id")
        var modifyOptions: NSFileProviderModifyItemOptions = []
        if failOnConflict, #available(macOS 26.0, *) {
            modifyOptions.insert(.failOnConflict)
        }
        if call == .delete {
            let error: Error? = await withCheckedContinuation { continuation in
                _ = extensionUnderTest.deleteItem(identifier: NSFileProviderItemIdentifier("doc"), baseVersion: version, options: [],
                                                  request: NSFileProviderRequest()) { continuation.resume(returning: $0) }
            }
            return (nil, error)
        }
        let result = WriteResult(self, call.rawValue)
        switch call {
        case .create:
            _ = extensionUnderTest.createItem(basedOn: SystemItem(parent: "parent-id"), fields: [.filename], contents: nil, options: [],
                                              request: NSFileProviderRequest(), completionHandler: result.complete)
        case .renameItem:
            _ = extensionUnderTest.modifyItem(item, baseVersion: version, changedFields: [.filename], contents: nil, options: modifyOptions,
                                              request: NSFileProviderRequest(), completionHandler: result.complete)
        case .moveItem:
            _ = extensionUnderTest.modifyItem(item, baseVersion: version, changedFields: [.parentItemIdentifier, .filename], contents: nil,
                                              options: modifyOptions, request: NSFileProviderRequest(), completionHandler: result.complete)
        case .editContents:
            _ = extensionUnderTest.modifyItem(item, baseVersion: version, changedFields: [.contents], contents: contents, options: modifyOptions,
                                              request: NSFileProviderRequest(), completionHandler: result.complete)
        case .delete:
            break
        }
        await fulfillment(of: [result.done], timeout: 3)
        return (result.item, result.error)
    }

    func testEveryCodeOfTheAppForEveryWriteCallWithAndWithoutAMissingIdentifier() async throws {
        var failure: NSError?
        backend.createItem = { _, _, _, _, _, reply in reply(nil, 0, false, failure) }
        backend.modifyItem = { _, _, _, _, _, _, reply in reply(nil, 0, false, failure) }
        backend.deleteItem = { _, _, _, reply in reply(failure) }
        let contents = try makeTemporaryDirectory(self).appendingPathComponent("staged")
        try Data("x".utf8).write(to: contents)
        var cells = 0

        // 0 and 99: codes this extension does not know
        for code in Array(1 ... 15) + [0, 99] {
            for call in Call.allCases {
                for missing in Missing.allCases {
                    for failOnConflict in [false, true] where call != .create && call != .delete || !failOnConflict {
                        cells += 1
                        let cell = "code \(code) \(call.rawValue) missing=\(missing) failOnConflict=\(failOnConflict)"
                        failure = appError(code, missing)

                        let (item, error) = await perform(call, failOnConflict: failOnConflict, contents: contents)

                        XCTAssertNil(item, cell)
                        guard let expected = expected(code, call, missing, failOnConflict: failOnConflict) else {
                            XCTAssertNil(error, cell)
                            continue
                        }
                        let actual = error.map {
                            Expected(domain: $0.nsError.domain, code: $0.nsError.code,
                                     missing: $0.nsError.userInfo[NSFileProviderErrorNonExistentItemIdentifierKey] as? String)
                        }
                        XCTAssertEqual(actual, expected, cell)
                        XCTAssertEqual(error?.nsError.localizedDescription, "app says \(code)", "the app's message survives: \(cell)")
                    }
                }
            }
        }
        // 17 codes x (create, delete once; three modifies twice) x 3 identifiers
        XCTAssertEqual(cells, 17 * (1 + 1 + 3 * 2) * 3)
    }
}
