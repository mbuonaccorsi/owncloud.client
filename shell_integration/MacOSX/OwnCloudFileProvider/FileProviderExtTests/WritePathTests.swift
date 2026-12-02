// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import UniformTypeIdentifiers
import XCTest

/// The outcome of one createItem / modifyItem.
final class WriteResult: @unchecked Sendable {
    let done: XCTestExpectation
    private(set) var item: NSFileProviderItem?
    private(set) var remainingFields: NSFileProviderItemFields = []
    private(set) var shouldFetchContent = false
    private(set) var error: Error?

    init(_ testCase: XCTestCase, _ description: String = "write completed") {
        done = testCase.expectation(description: description)
    }

    func complete(_ item: NSFileProviderItem?, _ remainingFields: NSFileProviderItemFields, _ shouldFetchContent: Bool, _ error: Error?) {
        self.item = item
        self.remainingFields = remainingFields
        self.shouldFetchContent = shouldFetchContent
        self.error = error
        done.fulfill()
    }
}

/// What the app was given by one createItem / modifyItem / deleteItem.
final class WriteCall: @unchecked Sendable {
    var identifier: String?
    var dictionary: [AnyHashable: Any]?
    var baseVersion: [AnyHashable: Any]?
    var fields: UInt?
    var options: UInt?
    var transferId: String?
    var handle: FileHandle?
    /// Examined while the call was in flight, as the app does.
    var handleIsRegularFile = false
    var handleAccessMode: Int32 = -1
    var bytes: Data?

    /// Records the handle the way the app's Descriptor::check sees it, and the bytes it would upload.
    func examine(_ handle: FileHandle?) {
        self.handle = handle
        guard let handle else {
            return
        }
        let fd = handle.fileDescriptor
        var info = stat()
        handleIsRegularFile = fstat(fd, &info) == 0 && info.st_mode & S_IFMT == S_IFREG
        handleAccessMode = fcntl(fd, F_GETFL) & O_ACCMODE
        var data = Data()
        var buffer = [UInt8](repeating: 0, count: 4096)
        var offset: off_t = 0
        while true {
            let count = pread(fd, &buffer, buffer.count, offset)
            guard count > 0 else {
                break
            }
            data.append(contentsOf: buffer[0 ..< count])
            offset += off_t(count)
        }
        bytes = data
    }
}

/// An item of the system: not the extension's Item, with the optional properties a test sets.
final class SystemItem: NSObject, NSFileProviderItem {
    let itemIdentifier: NSFileProviderItemIdentifier
    let parentItemIdentifier: NSFileProviderItemIdentifier
    let filename: String
    let contentType: UTType
    let documentSize: NSNumber?
    let contentModificationDate: Date?
    let itemVersion: NSFileProviderItemVersion
    let capabilities: NSFileProviderItemCapabilities
    let isShared: Bool
    let contentPolicy: NSFileProviderContentPolicy

    init(identifier: String = "NSFileProviderPlaceholder-1", parent: String = "folder-id", filename: String = "Notes.txt",
         contentType: UTType = .plainText, size: NSNumber? = 12, modified: Date? = Date(timeIntervalSince1970: 1_700_000_123.75),
         version: NSFileProviderItemVersion = NSFileProviderItemVersion(contentVersion: Data("cv".utf8), metadataVersion: Data("mv".utf8)),
         capabilities: NSFileProviderItemCapabilities = [.allowsReading, .allowsWriting], isShared: Bool = true,
         contentPolicy: NSFileProviderContentPolicy = .downloadLazily) {
        itemIdentifier = NSFileProviderItemIdentifier(identifier)
        parentItemIdentifier = NSFileProviderItemIdentifier(parent)
        self.filename = filename
        self.contentType = contentType
        documentSize = size
        contentModificationDate = modified
        itemVersion = version
        self.capabilities = capabilities
        self.isShared = isShared
        self.contentPolicy = contentPolicy
    }
}

/// An item of the system with nothing but the required properties.
final class BareItem: NSObject, NSFileProviderItem {
    let itemIdentifier = NSFileProviderItemIdentifier("bare")
    let parentItemIdentifier = NSFileProviderItemIdentifier.rootContainer
    let filename = "Bare"
}

final class WritePathTests: XCTestCase {
    private func makeExtension(_ backend: MockBackend, timing: BackendConnection.Timing = fastTiming, connected: Bool = true) async throws
        -> (FileProviderExtension, BackendConnection) {
        let connection: BackendConnection
        if connected {
            connection = await makeConnectedBackend(backend, timing: timing).connection
        } else {
            connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: timing, ring: {}, terminate: { XCTFail("terminated: \($0)") })
        }
        let directory = try makeTemporaryDirectory(self)
        let ext = FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                        configuration: makeConfiguration(), backend: connection,
                                        temporaryDirectory: { directory }, terminate: { _ in XCTFail("terminated") })
        addTeardownBlock { ext.invalidate() }
        return (ext, connection)
    }

    /// A regular file with the given bytes, as the system stages contents.
    private func makeContents(_ text: String = "hello, upload") throws -> URL {
        let url = try makeTemporaryDirectory(self).appendingPathComponent("contents-\(UUID().uuidString)")
        try Data(text.utf8).write(to: url)
        return url
    }

    /// The app records createItem's arguments and replies with reply (default: the server's new item).
    private func recordCreate(_ backend: MockBackend, _ call: WriteCall,
                              reply: @escaping ([AnyHashable: Any]) -> ([AnyHashable: Any]?, UInt, Bool, Error?) = {
                                  (MockBackend.file("server-id", name: $0[OCFPItemFilenameKey] as? String), 0, false, nil)
                              }) {
        backend.createItem = { template, fields, handle, options, transferId, send in
            call.dictionary = template
            call.fields = fields
            call.options = options
            call.transferId = transferId
            call.examine(handle)
            let (item, remaining, fetch, error) = reply(template)
            send(item, remaining, fetch, error)
        }
    }

    private func recordModify(_ backend: MockBackend, _ call: WriteCall,
                              reply: @escaping ([AnyHashable: Any]) -> ([AnyHashable: Any]?, UInt, Bool, Error?) = {
                                  (MockBackend.file($0[OCFPItemIdKey] as? String ?? "?"), 0, false, nil)
                              }) {
        backend.modifyItem = { item, baseVersion, fields, handle, options, transferId, send in
            call.dictionary = item
            call.baseVersion = baseVersion
            call.fields = fields
            call.options = options
            call.transferId = transferId
            call.examine(handle)
            let (result, remaining, fetch, error) = reply(item)
            send(result, remaining, fetch, error)
        }
    }

    private func create(_ ext: FileProviderExtension, _ template: NSFileProviderItem, fields: NSFileProviderItemFields, contents: URL?,
                        options: NSFileProviderCreateItemOptions = []) async -> WriteResult {
        let result = WriteResult(self, "create")
        _ = ext.createItem(basedOn: template, fields: fields, contents: contents, options: options, request: NSFileProviderRequest(),
                           completionHandler: result.complete)
        await fulfillment(of: [result.done], timeout: 2)
        return result
    }

    private func modify(_ ext: FileProviderExtension, _ item: NSFileProviderItem, baseVersion: NSFileProviderItemVersion = WritePathTests.baseVersion,
                        fields: NSFileProviderItemFields, contents: URL?, options: NSFileProviderModifyItemOptions = []) async -> WriteResult {
        let result = WriteResult(self, "modify")
        _ = ext.modifyItem(item, baseVersion: baseVersion, changedFields: fields, contents: contents, options: options, request: NSFileProviderRequest(),
                           completionHandler: result.complete)
        await fulfillment(of: [result.done], timeout: 2)
        return result
    }

    private func delete(_ ext: FileProviderExtension, _ identifier: String, baseVersion: NSFileProviderItemVersion = WritePathTests.baseVersion,
                        options: NSFileProviderDeleteItemOptions = []) async -> Error? {
        await withCheckedContinuation { continuation in
            _ = ext.deleteItem(identifier: NSFileProviderItemIdentifier(identifier), baseVersion: baseVersion, options: options,
                               request: NSFileProviderRequest()) { continuation.resume(returning: $0) }
        }
    }

    private static let baseVersion = NSFileProviderItemVersion(contentVersion: Data("SHA1:base".utf8), metadataVersion: Data("\"etag\":2".utf8))

    // MARK: createItem

    func testCreateForwardsTheTemplateRawFieldsOptionsAndAReadHandleOnTheContents() async throws {
        let backend = MockBackend()
        let call = WriteCall()
        recordCreate(backend, call)
        let (ext, _) = try await makeExtension(backend)
        let contents = try makeContents("hello, upload")
        let fields: NSFileProviderItemFields = [.filename, .contents, .contentModificationDate, .creationDate, .tagData]
        let options: NSFileProviderCreateItemOptions = [.mayAlreadyExist, .deletionConflicted]

        let result = await create(ext, SystemItem(), fields: fields, contents: contents, options: options)

        XCTAssertNil(result.error)
        XCTAssertEqual(result.item?.itemIdentifier.rawValue, "server-id")
        XCTAssertEqual(result.item?.filename, "Notes.txt")
        XCTAssertEqual(result.remainingFields, [])
        XCTAssertFalse(result.shouldFetchContent)

        XCTAssertEqual(call.dictionary as NSDictionary?, [
            OCFPItemIdKey: "NSFileProviderPlaceholder-1",
            OCFPItemParentIdKey: "folder-id",
            OCFPItemFilenameKey: "Notes.txt",
            OCFPItemIsDirKey: false,
            OCFPItemSizeKey: 12,
            OCFPItemMtimeKey: 1_700_000_123,
            OCFPItemContentVersionKey: Data("cv".utf8),
            OCFPItemMetadataVersionKey: Data("mv".utf8),
            OCFPItemCapabilitiesKey: NSFileProviderItemCapabilities([.allowsReading, .allowsWriting]).rawValue,
            OCFPItemSharedKey: true,
            OCFPItemContentPolicyKey: NSFileProviderContentPolicy.downloadLazily.rawValue,
        ] as NSDictionary)
        XCTAssertEqual(call.fields, fields.rawValue, "the raw fields, discarded ones included")
        XCTAssertEqual(call.options, options.rawValue)
        XCTAssertNotNil(UUID(uuidString: call.transferId ?? ""), "a new transfer id")
        XCTAssertNotNil(call.handle)
        XCTAssertTrue(call.handleIsRegularFile)
        XCTAssertEqual(call.handleAccessMode, O_RDONLY, "open for reading, as the app requires")
        XCTAssertEqual(call.bytes, Data("hello, upload".utf8))
        XCTAssertThrowsError(try call.handle?.offset(), "closed before completing")
        XCTAssertEqual(try Data(contentsOf: contents), Data("hello, upload".utf8), "the system's file is left alone")
        XCTAssertEqual(backend.calls, ["hello", "createItem"])
    }

    func testCreateAFolderSendsADirectoryAndNoContents() async throws {
        let backend = MockBackend()
        let call = WriteCall()
        recordCreate(backend, call)
        let (ext, _) = try await makeExtension(backend)

        let result = await create(ext, SystemItem(filename: "Photos", contentType: .folder, size: nil), fields: [.filename, .contentModificationDate],
                                  contents: nil)

        XCTAssertNil(result.error)
        XCTAssertEqual(call.dictionary?[OCFPItemIsDirKey] as? Bool, true)
        XCTAssertEqual(call.dictionary?[OCFPItemSizeKey] as? Int64, 0)
        XCTAssertNil(call.handle)
    }

    /// A package as the system creates it: the template's type is a package, its contents a directory.
    private func makePackage() throws -> URL {
        let package = try makeTemporaryDirectory(self).appendingPathComponent("Talk.key", isDirectory: true)
        try FileManager.default.createDirectory(at: package.appendingPathComponent("Data"), withIntermediateDirectories: true)
        try Data("slides".utf8).write(to: package.appendingPathComponent("Index.zip"))
        return package
    }

    func testAPackageIsExcludedFromSync() async throws {
        let backend = MockBackend()
        let (ext, _) = try await makeExtension(backend)
        let package = try makePackage()
        // as Keynote declares it (not installed everywhere); .rtfd is declared by the system
        let keynote = try XCTUnwrap(UTType(filenameExtension: "key", conformingTo: .package))
        XCTAssertTrue(UTType.rtfd.conforms(to: .package))

        let created = await create(ext, SystemItem(filename: "Talk.key", contentType: keynote, size: 4096),
                                   fields: [.filename, .contents, .contentModificationDate, .creationDate], contents: package)
        let modified = await modify(ext, SystemItem(identifier: "doc", filename: "Talk.key", contentType: keynote), fields: [.contents],
                                    contents: package)
        // not even an empty folder: without contents a package is nothing the server can keep either
        let bare = await create(ext, SystemItem(filename: "Notes.rtfd", contentType: .rtfd), fields: [.filename], contents: nil)
        let rtfd = await create(ext, SystemItem(filename: "Notes.rtfd", contentType: .rtfd), fields: [.filename, .contents], contents: package)

        for result in [created, modified, bare, rtfd] {
            XCTAssertNil(result.item)
            assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.excludedFromSync.rawValue)
        }
        XCTAssertEqual(backend.calls, ["hello"], "nothing reaches the app")
        XCTAssertTrue(ext.transfers.activeTransferIds.isEmpty)
        XCTAssertEqual(try Data(contentsOf: package.appendingPathComponent("Index.zip")), Data("slides".utf8), "the package is left alone")
    }

    func testADirectoryOfTheServerIsAFolderWhateverItsName() throws {
        var dictionary = MockBackend.file("dir", name: "Talk.key")
        dictionary[OCFPItemIsDirKey] = true
        let item = try XCTUnwrap(Item(dictionary: dictionary))
        XCTAssertEqual(item.contentType, .folder)
        XCTAssertFalse(item.contentType.conforms(to: .package))
    }

    func testContentsAreOnlySentWithTheContentsField() async throws {
        let backend = MockBackend()
        let created = WriteCall()
        let modified = WriteCall()
        recordCreate(backend, created)
        recordModify(backend, modified)
        let (ext, _) = try await makeExtension(backend)
        let contents = try makeContents()

        let createResult = await create(ext, SystemItem(), fields: [.filename], contents: contents)
        let modifyResult = await modify(ext, SystemItem(identifier: "doc"), fields: [.filename, .lastUsedDate], contents: contents)

        XCTAssertNil(createResult.error)
        XCTAssertNil(modifyResult.error)
        XCTAssertEqual(backend.calls, ["hello", "createItem", "modifyItem"], "still forwarded")
        XCTAssertNil(created.handle)
        XCTAssertNil(modified.handle)
        XCTAssertNotNil(created.transferId)
    }

    func testDirectoryContentsAreExcludedWhateverTheDeclaredType() async throws {
        let backend = MockBackend()
        let (ext, _) = try await makeExtension(backend)
        let package = try makePackage()

        // a plain folder never carries contents: a directory as contents is a package in disguise
        let created = await create(ext, SystemItem(filename: "Photos", contentType: .folder, size: nil), fields: [.filename, .contents],
                                   contents: package)
        // a server folder named Talk.key, saved by Keynote as a package: its edits cannot be uploaded
        let edited = await modify(ext, SystemItem(identifier: "dir", filename: "Talk.key", contentType: .folder), fields: [.contents, .contentModificationDate],
                                  contents: package)

        for result in [created, edited] {
            XCTAssertNil(result.item)
            assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.excludedFromSync.rawValue)
        }
        XCTAssertEqual(backend.calls, ["hello"], "nothing reaches the app")
    }

    func testASymbolicLinkDescribedByTheItemIsExcludedFromSync() async throws {
        let backend = MockBackend()
        let (ext, _) = try await makeExtension(backend)
        // the system describes a link through the item (type, target path), with no contents URL
        let link = SystemItem(filename: "shortcut", contentType: .symbolicLink, size: nil)

        let created = await create(ext, link, fields: [.filename, .contentModificationDate], contents: nil)
        let createdWithContentsField = await create(ext, link, fields: [.filename, .contents], contents: nil)
        let renamed = await modify(ext, SystemItem(identifier: "doc", filename: "shortcut 2", contentType: .symbolicLink, size: nil),
                                   fields: [.filename], contents: nil)

        for result in [created, createdWithContentsField, renamed] {
            XCTAssertNil(result.item)
            assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.excludedFromSync.rawValue)
        }
        XCTAssertEqual(backend.calls, ["hello"], "never a file without contents at the app")
    }

    func testContentsThatAreNotARegularFileAreExcludedFromSync() async throws {
        let backend = MockBackend()
        let (ext, _) = try await makeExtension(backend)
        let directory = try makeTemporaryDirectory(self)
        // a directory as the contents of a file
        let folder = directory.appendingPathComponent("Bundle", isDirectory: true)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: false)
        let link = directory.appendingPathComponent("link")
        try FileManager.default.createSymbolicLink(at: link, withDestinationURL: try makeContents())
        let fifo = directory.appendingPathComponent("fifo")
        XCTAssertEqual(mkfifo(fifo.path, 0o600), 0)

        for url in [folder, link, fifo] {
            let start = Date()
            let created = await create(ext, SystemItem(), fields: [.filename, .contents], contents: url)
            let modified = await modify(ext, SystemItem(identifier: "doc"), fields: [.contents], contents: url)

            for result in [created, modified] {
                XCTAssertNil(result.item, url.lastPathComponent)
                assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.excludedFromSync.rawValue)
            }
            XCTAssertLessThan(Date().timeIntervalSince(start), 1.0, "\(url.lastPathComponent): never blocks")
        }
        XCTAssertEqual(backend.calls, ["hello"], "nothing reaches the app")
    }

    func testUnreadableContentsFailLocally() async throws {
        let backend = MockBackend()
        let (ext, _) = try await makeExtension(backend)
        let missing = try makeTemporaryDirectory(self).appendingPathComponent("vanished")

        let created = await create(ext, SystemItem(), fields: [.filename, .contents], contents: missing)
        let modified = await modify(ext, SystemItem(identifier: "doc"), fields: [.contents], contents: missing)

        for result in [created, modified] {
            XCTAssertNil(result.item)
            assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)
            let underlying = result.error?.nsError.userInfo[NSUnderlyingErrorKey] as? NSError
            XCTAssertEqual(underlying?.domain, NSPOSIXErrorDomain)
            XCTAssertEqual(underlying?.code, Int(ENOENT))
        }
        XCTAssertEqual(backend.calls, ["hello"], "nothing reaches the app")
    }

    func testCreateErrors() async throws {
        let backend = MockBackend()
        let existing = MockBackend.file("existing-id", name: "Notes.txt", parent: "folder-id")
        var reply: Error = MockBackend.error(.filenameCollision, "exists", item: existing)
        backend.createItem = { _, _, _, _, _, send in send(nil, 0, false, reply) }
        let (ext, _) = try await makeExtension(backend)

        let collision = await create(ext, SystemItem(), fields: [.filename], contents: nil)
        assertError(collision.error, NSFileProviderErrorDomain, NSFileProviderError.Code.filenameCollision.rawValue)
        XCTAssertEqual((collision.error?.nsError.userInfo[NSFileProviderErrorItemKey] as? NSFileProviderItem)?.itemIdentifier.rawValue, "existing-id")

        reply = MockBackend.error(.excludedFromSync, ".DS_Store")
        let excluded = await create(ext, SystemItem(filename: ".DS_Store"), fields: [.filename], contents: nil)
        assertError(excluded.error, NSFileProviderErrorDomain, NSFileProviderError.Code.excludedFromSync.rawValue)

        reply = MockBackend.error(.noSuchItem, "the folder is gone")
        let orphan = await create(ext, SystemItem(), fields: [.filename], contents: nil)
        assertError(orphan.error, NSFileProviderErrorDomain, NSFileProviderError.Code.noSuchItem.rawValue)
        XCTAssertEqual(orphan.error?.nsError.userInfo[NSFileProviderErrorNonExistentItemIdentifierKey] as? String, "folder-id",
                       "what is missing is the parent")

        reply = MockBackend.error(.versionConflict)
        let conflict = await create(ext, SystemItem(), fields: [.filename], contents: nil)
        assertError(conflict.error, NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)
    }

    // MARK: modifyItem

    func testModifyForwardsTheItemBaseVersionRawFieldsOptionsAndContents() async throws {
        let backend = MockBackend()
        let call = WriteCall()
        recordModify(backend, call)
        let (ext, _) = try await makeExtension(backend)
        let contents = try makeContents("new bytes")
        // the item as the app sent it, back as it came
        let appItem = MockBackend.file("doc", name: "Doc.txt", size: 9)
        let item = try XCTUnwrap(Item(dictionary: appItem))
        let fields: NSFileProviderItemFields = [.contents, .contentModificationDate, .tagData, .extendedAttributes]
        var options: NSFileProviderModifyItemOptions = [.mayAlreadyExist]
        if #available(macOS 26.0, *) {
            options.insert(.failOnConflict)
        }

        let result = await modify(ext, item, fields: fields, contents: contents, options: options)

        XCTAssertNil(result.error)
        XCTAssertEqual(result.item?.itemIdentifier.rawValue, "doc")
        XCTAssertEqual(call.dictionary as NSDictionary?, appItem as NSDictionary, "every key of the app's item, unchanged")
        XCTAssertEqual(call.baseVersion as NSDictionary?, [
            OCFPBaseVersionContentVersionKey: Data("SHA1:base".utf8),
            OCFPBaseVersionMetadataVersionKey: Data("\"etag\":2".utf8),
        ] as NSDictionary)
        XCTAssertEqual(call.fields, fields.rawValue, "the raw fields, discarded ones included")
        XCTAssertEqual(call.options, options.rawValue)
        XCTAssertNotNil(UUID(uuidString: call.transferId ?? ""))
        XCTAssertTrue(call.handleIsRegularFile)
        XCTAssertEqual(call.handleAccessMode, O_RDONLY)
        XCTAssertEqual(call.bytes, Data("new bytes".utf8))
        XCTAssertThrowsError(try call.handle?.offset(), "closed before completing")
    }

    func testModifyMetadataOnlySendsNoContents() async throws {
        let backend = MockBackend()
        let call = WriteCall()
        recordModify(backend, call)
        let (ext, _) = try await makeExtension(backend)

        for fields: NSFileProviderItemFields in [.filename, .parentItemIdentifier, .contentModificationDate, [.filename, .parentItemIdentifier]] {
            let result = await modify(ext, SystemItem(identifier: "doc", parent: "other-folder", filename: "Renamed.txt"), fields: fields, contents: nil)
            XCTAssertNil(result.error)
            XCTAssertEqual(call.fields, fields.rawValue)
            XCTAssertEqual(call.dictionary?[OCFPItemFilenameKey] as? String, "Renamed.txt")
            XCTAssertEqual(call.dictionary?[OCFPItemParentIdKey] as? String, "other-folder")
            XCTAssertNil(call.handle)
        }
    }

    func testTheReplyPassesThrough() async throws {
        let backend = MockBackend()
        var server = MockBackend.file("doc", name: "Doc.txt", size: 77)
        server[OCFPItemContentVersionKey] = Data("SHA1:server".utf8)
        recordModify(backend, WriteCall()) { _ in (server, NSFileProviderItemFields.tagData.rawValue, true, nil) }
        let (ext, _) = try await makeExtension(backend)

        let result = await modify(ext, SystemItem(identifier: "doc"), fields: [.contents], contents: try makeContents())

        XCTAssertNil(result.error)
        XCTAssertEqual(result.item?.itemVersion?.contentVersion, Data("SHA1:server".utf8))
        XCTAssertEqual(result.item?.documentSize??.int64Value, 77)
        XCTAssertEqual(result.remainingFields, .tagData, "as the app replied")
        XCTAssertTrue(result.shouldFetchContent, "as the app replied")
    }

    func testNoItemAndNoErrorIsNotMatchedOnlyForMayAlreadyExistWithoutContents() async throws {
        let backend = MockBackend()
        let call = WriteCall()
        recordCreate(backend, call) { _ in (nil, 0, false, nil) }
        let (ext, _) = try await makeExtension(backend)
        let contents = try makeContents()

        // a file found without contents (no URL at all): the system keeps what it has
        let notMatched = await create(ext, SystemItem(), fields: [.filename], contents: nil, options: [.mayAlreadyExist])
        XCTAssertNil(notMatched.error)
        XCTAssertNil(notMatched.item)
        XCTAssertEqual(notMatched.remainingFields, [])
        XCTAssertFalse(notMatched.shouldFetchContent)

        // otherwise a nil item makes the system delete what it has locally:
        // a URL without the contents field (no handle is sent, but the local contents exist)
        let urlWithoutContentsField = await create(ext, SystemItem(), fields: [.filename], contents: contents, options: [.mayAlreadyExist])
        XCTAssertNil(call.handle)
        // a folder never has contents; the system would delete it recursively (a reimported Drafts/ with unuploaded files)
        let folder = await create(ext, SystemItem(filename: "Drafts", contentType: .folder, size: nil), fields: [.filename], contents: nil,
                                  options: [.mayAlreadyExist])
        let directory = await create(ext, SystemItem(filename: "Drafts", contentType: .directory, size: nil), fields: [.filename], contents: nil,
                                     options: [.mayAlreadyExist])
        // with contents: a never uploaded file on reimport
        let withContents = await create(ext, SystemItem(), fields: [.filename, .contents], contents: contents, options: [.mayAlreadyExist])
        XCTAssertThrowsError(try XCTUnwrap(call.handle).offset(), "the handle is closed")
        let plain = await create(ext, SystemItem(), fields: [.filename], contents: nil)

        for (row, result) in [("URL without .contents", urlWithoutContentsField), ("folder", folder), ("directory", directory),
                              ("contents", withContents), ("no mayAlreadyExist", plain)] {
            XCTAssertNil(result.item, row)
            XCTAssertEqual(result.error?.nsError.domain, NSFileProviderErrorDomain, row)
            XCTAssertEqual(result.error?.nsError.code, NSFileProviderError.Code.cannotSynchronize.rawValue, row)
        }
        XCTAssertEqual(backend.calls.filter { $0 == "createItem" }.count, 6)
    }

    func testAnUnusableReplyItemCannotSynchronize() async throws {
        let backend = MockBackend()
        backend.createItem = { _, _, _, _, _, send in send([OCFPItemIdKey: "no-parent"], 0, false, nil) }
        backend.modifyItem = { _, _, _, _, _, _, send in send(nil, 0, false, nil) }
        let (ext, _) = try await makeExtension(backend)

        let created = await create(ext, SystemItem(), fields: [.filename], contents: nil, options: [.mayAlreadyExist])
        let modified = await modify(ext, SystemItem(identifier: "doc"), fields: [.filename], contents: nil, options: [.mayAlreadyExist])

        for result in [created, modified] {
            XCTAssertNil(result.item)
            assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)
        }
    }

    func testAVersionConflictFailsOnConflictOnlyWhenTheSystemAskedForIt() async throws {
        let backend = MockBackend()
        backend.modifyItem = { _, _, _, _, _, _, send in send(nil, 0, false, MockBackend.error(.versionConflict, "412")) }
        let (ext, _) = try await makeExtension(backend)

        let plain = await modify(ext, SystemItem(identifier: "doc"), fields: [.contents], contents: try makeContents())
        assertError(plain.error, NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)

        if #available(macOS 26.0, *) {
            let failing = await modify(ext, SystemItem(identifier: "doc"), fields: [.contents], contents: try makeContents(), options: [.failOnConflict])
            assertError(failing.error, NSFileProviderErrorDomain, NSFileProviderError.Code.localVersionConflictingWithServer.rawValue)
        }
    }

    private func missingIdentifier(_ result: WriteResult, file: StaticString = #filePath, line: UInt = #line) -> String? {
        assertError(result.error, NSFileProviderErrorDomain, NSFileProviderError.Code.noSuchItem.rawValue, file: file, line: line)
        return result.error?.nsError.userInfo[NSFileProviderErrorNonExistentItemIdentifierKey] as? String
    }

    func testModifyNoSuchItemNamesTheItemOrTheNewParent() async throws {
        let backend = MockBackend()
        backend.modifyItem = { _, _, _, _, _, _, send in send(nil, 0, false, MockBackend.error(.noSuchItem, "not on the server")) }
        let (ext, _) = try await makeExtension(backend)
        let moved = SystemItem(identifier: "doc", parent: "new-parent")

        let renamed = await modify(ext, moved, fields: [.filename], contents: nil)
        XCTAssertEqual(missingIdentifier(renamed), "doc", "the item is gone")
        let edited = await modify(ext, moved, fields: [.contents], contents: try makeContents())
        XCTAssertEqual(missingIdentifier(edited), "doc")
        // a move into a folder the app doesn't know: the folder is gone, never the user's file
        let reparented = await modify(ext, moved, fields: [.parentItemIdentifier], contents: nil)
        XCTAssertEqual(missingIdentifier(reparented), "new-parent")
        let movedAndRenamed = await modify(ext, moved, fields: [.parentItemIdentifier, .filename, .contents], contents: try makeContents())
        XCTAssertEqual(missingIdentifier(movedAndRenamed), "new-parent")
    }

    func testTheAppsMissingIdentifierWins() async throws {
        let backend = MockBackend()
        let error = NSError(domain: OCFPErrorDomain, code: OCFPErrorCode.noSuchItem.rawValue,
                            userInfo: [NSLocalizedDescriptionKey: "gone", OCFPErrorMissingIdentifierKey: "tombstoned-folder"])
        backend.createItem = { _, _, _, _, _, send in send(nil, 0, false, error) }
        backend.modifyItem = { _, _, _, _, _, _, send in send(nil, 0, false, error) }
        backend.item = { _, send in send(nil, error) }
        let (ext, _) = try await makeExtension(backend)

        let created = await create(ext, SystemItem(), fields: [.filename], contents: nil)
        XCTAssertEqual(missingIdentifier(created), "tombstoned-folder")
        let renamed = await modify(ext, SystemItem(identifier: "doc"), fields: [.filename], contents: nil)
        XCTAssertEqual(missingIdentifier(renamed), "tombstoned-folder")
        let looked: Error? = await withCheckedContinuation { continuation in
            _ = ext.item(for: NSFileProviderItemIdentifier("doc"), request: NSFileProviderRequest()) { continuation.resume(returning: $1) }
        }
        XCTAssertEqual(looked?.nsError.userInfo[NSFileProviderErrorNonExistentItemIdentifierKey] as? String, "tombstoned-folder")
    }

    // MARK: deleteItem

    func testDeleteForwardsTheIdentifierBaseVersionAndRawOptions() async throws {
        let backend = MockBackend()
        let call = WriteCall()
        backend.deleteItem = { identifier, baseVersion, options, reply in
            call.identifier = identifier
            call.baseVersion = baseVersion
            call.options = options
            reply(nil)
        }
        let (ext, _) = try await makeExtension(backend)

        let error = await delete(ext, "folder-id", options: [.recursive])

        XCTAssertNil(error)
        XCTAssertEqual(call.identifier, "folder-id")
        XCTAssertEqual(call.baseVersion as NSDictionary?, [
            OCFPBaseVersionContentVersionKey: Data("SHA1:base".utf8),
            OCFPBaseVersionMetadataVersionKey: Data("\"etag\":2".utf8),
        ] as NSDictionary)
        XCTAssertEqual(call.options, NSFileProviderDeleteItemOptions.recursive.rawValue)
        XCTAssertEqual(backend.calls, ["hello", "deleteItem"])
    }

    func testDeleteErrors() async throws {
        let backend = MockBackend()
        let newer = MockBackend.file("doc", name: "Doc.txt")
        var reply: Error = MockBackend.error(.deletionRejected, "changed on the server", item: newer)
        backend.deleteItem = { _, _, _, send in send(reply) }
        let (ext, _) = try await makeExtension(backend)

        let rejected = await delete(ext, "doc")
        assertError(rejected, NSFileProviderErrorDomain, NSFileProviderError.Code.deletionRejected.rawValue)
        XCTAssertEqual((rejected?.nsError.userInfo[NSFileProviderErrorItemKey] as? NSFileProviderItem)?.itemIdentifier.rawValue, "doc")

        reply = MockBackend.error(.directoryNotEmpty)
        assertError(await delete(ext, "folder"), NSFileProviderErrorDomain, NSFileProviderError.Code.directoryNotEmpty.rawValue)

        reply = MockBackend.error(.serverUnreachable)
        assertServerUnreachable(await delete(ext, "doc"))
    }

    func testDeletingAnItemTheAppDoesNotKnowSucceeds() async throws {
        let backend = MockBackend()
        backend.deleteItem = { _, _, _, send in send(MockBackend.error(.noSuchItem, "already gone")) }
        let (ext, _) = try await makeExtension(backend)

        let error = await delete(ext, "gone")

        XCTAssertNil(error, "else the system retries forever")
        XCTAssertEqual(backend.calls, ["hello", "deleteItem"])
    }

    func testCancellingADeleteWaitingForTheAppEndsIt() async throws {
        let backend = MockBackend()
        let (ext, connection) = try await makeExtension(backend, timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), connected: false)

        let done = expectation(description: "delete")
        var failure: Error?
        let progress = ext.deleteItem(identifier: NSFileProviderItemIdentifier("doc"), baseVersion: Self.baseVersion, request: NSFileProviderRequest()) {
            failure = $0
            done.fulfill()
        }
        try await Task.sleep(for: .milliseconds(100))
        let start = Date()
        progress.cancel()
        await fulfillment(of: [done], timeout: 2)

        XCTAssertLessThan(Date().timeIntervalSince(start), 1.0)
        assertError(failure, NSCocoaErrorDomain, CocoaError.Code.userCancelled.rawValue)
        await connection.attach(BackendLink(channel: MockChannel(backend: backend)))
        _ = await waitUntil { await connection.isConnected }
        XCTAssertEqual(backend.calls, ["hello"], "never sent")
    }

    // MARK: Transfers

    func testEachWriteIsANewTransfer() async throws {
        let backend = MockBackend()
        let first = WriteCall()
        let second = WriteCall()
        let third = WriteCall()
        let (ext, _) = try await makeExtension(backend)

        recordCreate(backend, first)
        _ = await create(ext, SystemItem(), fields: [.filename, .contents], contents: try makeContents())
        recordCreate(backend, second)
        _ = await create(ext, SystemItem(), fields: [.filename], contents: nil)
        recordModify(backend, third)
        _ = await modify(ext, SystemItem(identifier: "doc"), fields: [.contents], contents: try makeContents())

        let ids = [first, second, third].compactMap(\.transferId)
        XCTAssertEqual(ids.count, 3)
        XCTAssertEqual(Set(ids).count, 3, "a new transfer id each")
        XCTAssertTrue(ext.transfers.activeTransferIds.isEmpty, "every transfer ended")
    }

    func testUploadProgressFollowsTheApp() async throws {
        let backend = MockBackend()
        let reply = HeldReply<Void>()
        var transferId: String?
        backend.modifyItem = { item, _, _, _, _, id, send in
            transferId = id
            reply.hold { send(MockBackend.file(item[OCFPItemIdKey] as? String ?? "?"), 0, false, nil) }
        }
        let (ext, _) = try await makeExtension(backend)

        let result = WriteResult(self)
        let progress = ext.modifyItem(SystemItem(identifier: "doc"), baseVersion: Self.baseVersion, changedFields: [.contents],
                                      contents: try makeContents(), request: NSFileProviderRequest(), completionHandler: result.complete)
        _ = await waitUntil { reply.isHeld }
        let id = try XCTUnwrap(transferId)
        XCTAssertEqual(ext.transfers.activeTransferIds, [id])

        ext.serviceSource.transferProgress(forTransferId: id, completed: 400, total: 1000)
        XCTAssertEqual(progress.totalUnitCount, 1000)
        XCTAssertEqual(progress.completedUnitCount, 400)

        reply.release(())
        await fulfillment(of: [result.done], timeout: 2)
        XCTAssertNil(result.error)
        XCTAssertTrue(ext.transfers.activeTransferIds.isEmpty)
    }

    func testCancellingAnUploadCancelsTheTransferAtTheApp() async throws {
        let backend = MockBackend()
        let reply = HeldReply<Error>()
        let call = WriteCall()
        backend.createItem = { _, _, handle, _, id, send in
            call.transferId = id
            call.examine(handle)
            reply.hold { send(nil, 0, false, $0) }
        }
        let (ext, _) = try await makeExtension(backend)

        let result = WriteResult(self)
        let progress = ext.createItem(basedOn: SystemItem(), fields: [.filename, .contents], contents: try makeContents(), request: NSFileProviderRequest(),
                                      completionHandler: result.complete)
        _ = await waitUntil { reply.isHeld }
        progress.cancel()
        let cancelled = await waitUntil { !backend.cancelledTransfers.isEmpty }

        XCTAssertTrue(cancelled)
        XCTAssertEqual(backend.cancelledTransfers, [try XCTUnwrap(call.transferId)])
        XCTAssertNoThrow(try call.handle?.offset(), "the app may still read until it answers")
        reply.release(MockBackend.error(.cancelled, "cancelled"))
        await fulfillment(of: [result.done], timeout: 2)
        assertError(result.error, NSCocoaErrorDomain, CocoaError.Code.userCancelled.rawValue)
        XCTAssertThrowsError(try call.handle?.offset(), "closed")
        XCTAssertTrue(ext.transfers.activeTransferIds.isEmpty)
    }

    func testCancellingBeforeTheAppConnectsNeverStartsTheUpload() async throws {
        let backend = MockBackend()
        let (ext, connection) = try await makeExtension(backend, timing: .init(waitTimeout: .seconds(5), bellInterval: .milliseconds(50)), connected: false)

        let result = WriteResult(self)
        let progress = ext.modifyItem(SystemItem(identifier: "doc"), baseVersion: Self.baseVersion, changedFields: [.contents],
                                      contents: try makeContents(), request: NSFileProviderRequest(), completionHandler: result.complete)
        try await Task.sleep(for: .milliseconds(100))
        let start = Date()
        progress.cancel()
        await fulfillment(of: [result.done], timeout: 2)

        XCTAssertLessThan(Date().timeIntervalSince(start), 1.0)
        assertError(result.error, NSCocoaErrorDomain, CocoaError.Code.userCancelled.rawValue)
        XCTAssertTrue(ext.transfers.activeTransferIds.isEmpty)
        await connection.attach(BackendLink(channel: MockChannel(backend: backend)))
        _ = await waitUntil { await connection.isConnected }
        XCTAssertEqual(backend.calls, ["hello"], "the app never hears of it")
    }

    func testLosingTheConnectionMidUploadFailsWithServerUnreachableAndClosesTheHandle() async throws {
        let backend = MockBackend()
        let reply = HeldReply<Void>()
        let call = WriteCall()
        backend.createItem = { _, _, handle, _, _, send in
            call.examine(handle)
            reply.hold { send(MockBackend.file("late"), 0, false, nil) }
        }
        let (connection, link, _, _) = await makeConnectedBackend(backend)
        let transfers = Transfers(backend: connection, temporaryDirectory: { URL(fileURLWithPath: "/nonexistent") })

        let result = WriteResult(self)
        _ = transfers.create(SystemItem(), fields: [.filename, .contents], contents: try makeContents(), options: [], completionHandler: result.complete)
        _ = await waitUntil { reply.isHeld }
        link.fail(BackendConnection.unreachable("test"))
        await connection.detach(link)
        await fulfillment(of: [result.done], timeout: 2)

        assertServerUnreachable(result.error)
        XCTAssertThrowsError(try call.handle?.offset(), "closed")
        reply.release(()) // a late reply goes nowhere
    }

    // MARK: Contents handle

    private func handle(_ contents: Transfers.Contents, file: StaticString = #filePath, line: UInt = #line) throws -> FileHandle {
        guard case .regularFile(let handle) = contents else {
            XCTFail("not a regular file: \(contents)", file: file, line: line)
            throw CocoaError(.fileReadUnknown)
        }
        return handle
    }

    func testOpenContents() throws {
        let file = try makeContents("abc")
        let handle = try handle(try Transfers.openContents(file))
        XCTAssertEqual(fcntl(handle.fileDescriptor, F_GETFL) & O_NONBLOCK, 0, "a plain blocking descriptor for the app")
        XCTAssertEqual(fcntl(handle.fileDescriptor, F_GETFD) & FD_CLOEXEC, FD_CLOEXEC)
        XCTAssertEqual(try handle.readToEnd(), Data("abc".utf8))
        try handle.close()

        let empty = try makeContents("")
        XCTAssertEqual(try self.handle(try Transfers.openContents(empty)).availableData, Data(), "an empty file is a regular file")

        let directory = try makeTemporaryDirectory(self)
        guard case .directory = try Transfers.openContents(directory) else {
            return XCTFail("a directory")
        }
        let link = directory.appendingPathComponent("link")
        try FileManager.default.createSymbolicLink(at: link, withDestinationURL: file)
        guard case .other = try Transfers.openContents(link) else {
            return XCTFail("a link is not followed")
        }
        let fifo = directory.appendingPathComponent("fifo")
        XCTAssertEqual(mkfifo(fifo.path, 0o600), 0)
        guard case .other = try Transfers.openContents(fifo) else {
            return XCTFail("a pipe")
        }
        XCTAssertThrowsError(try Transfers.openContents(directory.appendingPathComponent("missing")))
    }

    // MARK: Item dictionaries

    func testAnItemOfTheAppRoundTrips() throws {
        for appItem in [MockBackend.file("f", name: "Ame\u{0301}lie.txt", size: 42), Self.directory, Self.everything] {
            let item = try XCTUnwrap(Item(dictionary: appItem))
            let dictionary = Item.dictionary(of: item)
            XCTAssertEqual(dictionary as NSDictionary, appItem as NSDictionary, "\(appItem[OCFPItemIdKey] ?? "")")

            let again = try XCTUnwrap(Item(dictionary: dictionary))
            XCTAssertEqual(again.itemIdentifier, item.itemIdentifier)
            XCTAssertEqual(again.parentItemIdentifier, item.parentItemIdentifier)
            XCTAssertEqual(Array(again.filename.unicodeScalars), Array(item.filename.unicodeScalars))
            XCTAssertEqual(again.isDirectory, item.isDirectory)
            XCTAssertEqual(again.documentSize, item.documentSize)
            XCTAssertEqual(again.contentModificationDate, item.contentModificationDate)
            XCTAssertEqual(again.itemVersion.contentVersion, item.itemVersion.contentVersion)
            XCTAssertEqual(again.itemVersion.metadataVersion, item.itemVersion.metadataVersion)
            XCTAssertEqual(again.capabilities, item.capabilities)
            XCTAssertEqual(again.isShared, item.isShared)
            XCTAssertEqual(again.contentPolicy, item.contentPolicy)
            XCTAssertEqual(again.isPinned, item.isPinned)
        }
    }

    private static let directory: [AnyHashable: Any] = [
        OCFPItemIdKey: "dir",
        OCFPItemParentIdKey: OCFPRootContainerId,
        OCFPItemFilenameKey: "Folder",
        OCFPItemIsDirKey: true,
        OCFPItemSizeKey: 0,
        OCFPItemMtimeKey: 1_600_000_000,
        OCFPItemContentVersionKey: Data("d".utf8),
        OCFPItemMetadataVersionKey: Data("d:3".utf8),
        OCFPItemCapabilitiesKey: 0x6D,
        OCFPItemSharedKey: false,
        OCFPItemContentPolicyKey: 3,
        OCFPItemPinnedKey: true,
    ]

    private static let everything: [AnyHashable: Any] = [
        OCFPItemIdKey: "all",
        OCFPItemParentIdKey: "p",
        OCFPItemFilenameKey: "big.bin",
        OCFPItemIsDirKey: false,
        OCFPItemSizeKey: Int64.max,
        OCFPItemMtimeKey: 0,
        OCFPItemContentVersionKey: Data(),
        OCFPItemMetadataVersionKey: Data([0, 255, 1]),
        OCFPItemCapabilitiesKey: 0xFF,
        OCFPItemSharedKey: true,
        OCFPItemContentPolicyKey: 2,
        OCFPItemPinnedKey: false,
    ]

    func testASystemItemBecomesTheAppsKeys() throws {
        let dictionary = Item.dictionary(of: SystemItem(modified: Date(timeIntervalSince1970: -1.5)))

        XCTAssertEqual(dictionary[OCFPItemMtimeKey] as? Int64, -2, "whole seconds, rounded down")
        XCTAssertNil(dictionary[OCFPItemPinnedKey], "the system has no pin")
        let item = try XCTUnwrap(Item(dictionary: dictionary))
        XCTAssertEqual(item.itemIdentifier.rawValue, "NSFileProviderPlaceholder-1")
        XCTAssertEqual(item.parentItemIdentifier.rawValue, "folder-id")
        XCTAssertEqual(item.contentType, .plainText)
        XCTAssertEqual(item.documentSize, 12)
        XCTAssertEqual(item.capabilities, [.allowsReading, .allowsWriting])
        XCTAssertTrue(item.isShared)
        XCTAssertEqual(item.contentPolicy, .downloadLazily)
    }

    func testABareSystemItemHasOnlyTheRequiredKeys() throws {
        let dictionary = Item.dictionary(of: BareItem())

        XCTAssertEqual(dictionary as NSDictionary, [
            OCFPItemIdKey: "bare",
            OCFPItemParentIdKey: OCFPRootContainerId,
            OCFPItemFilenameKey: "Bare",
            OCFPItemIsDirKey: false,
            OCFPItemSizeKey: 0,
        ] as NSDictionary)
        XCTAssertNotNil(Item(dictionary: dictionary))
    }

    func testValueTypesAreWhatTheAppReads() {
        let dictionary = Item.dictionary(of: SystemItem())
        for key in [OCFPItemIdKey, OCFPItemParentIdKey, OCFPItemFilenameKey] {
            XCTAssertTrue(dictionary[key] is NSString, key)
        }
        for key in [OCFPItemIsDirKey, OCFPItemSizeKey, OCFPItemMtimeKey, OCFPItemCapabilitiesKey, OCFPItemSharedKey, OCFPItemContentPolicyKey] {
            XCTAssertTrue(dictionary[key] is NSNumber, key)
        }
        for key in [OCFPItemContentVersionKey, OCFPItemMetadataVersionKey] {
            XCTAssertTrue(dictionary[key] is NSData, key)
        }
        XCTAssertTrue(PropertyListSerialization.propertyList(dictionary, isValidFor: .binary), "property-list values only")
        XCTAssertTrue(PropertyListSerialization.propertyList(Item.dictionary(of: Self.baseVersion), isValidFor: .binary))
    }

    // MARK: Info.plist

    func testTheExtensionDeclaresFailingUploadsOnConflict() throws {
        let plist = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("FileProviderExt/Info.plist")
        let info = try XCTUnwrap(try PropertyListSerialization.propertyList(from: Data(contentsOf: plist), format: nil) as? [String: Any])
        let attributes = try XCTUnwrap(info["NSExtension"] as? [String: Any])

        XCTAssertEqual(attributes["NSExtensionFileProviderSupportsFailingUploadOnConflict"] as? Bool, true)
    }
}

/// The write calls over a real NSXPCConnection, dialled in the way the app's host does.
final class WritePathOverXPCTests: XCTestCase {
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
        // the connection is made with the app's first message
        let pong = expectation(description: "ping replied")
        (app.remoteObjectProxy as! OCFPExtensionProtocol).ping { pong.fulfill() }
        await fulfillment(of: [pong], timeout: 2)
    }

    override func tearDown() async throws {
        appConnection?.invalidate()
        extensionUnderTest.invalidate()
        extensionUnderTest = nil
    }

    func testCreateModifyAndDeleteCrossTheWire() async throws {
        let created = WriteCall()
        let modified = WriteCall()
        let deleted = WriteCall()
        backend.createItem = { template, fields, handle, options, transferId, send in
            created.dictionary = template
            created.fields = fields
            created.options = options
            created.transferId = transferId
            created.examine(handle)
            send(MockBackend.file("server-id", name: template[OCFPItemFilenameKey] as? String), 0, false, nil)
        }
        backend.modifyItem = { item, baseVersion, fields, handle, options, _, send in
            modified.dictionary = item
            modified.baseVersion = baseVersion
            modified.fields = fields
            modified.options = options
            modified.examine(handle)
            send(MockBackend.file(item[OCFPItemIdKey] as? String ?? "?"), 0, true, nil)
        }
        backend.deleteItem = { identifier, baseVersion, options, send in
            deleted.identifier = identifier
            deleted.baseVersion = baseVersion
            deleted.options = options
            send(MockBackend.error(.deletionRejected, "newer on the server", item: MockBackend.file(identifier)))
        }
        let contents = try makeTemporaryDirectory(self).appendingPathComponent("staged")
        try Data("over the wire".utf8).write(to: contents)
        let version = NSFileProviderItemVersion(contentVersion: Data("SHA1:base".utf8), metadataVersion: Data("\"etag\":2".utf8))

        let create = WriteResult(self, "create")
        _ = extensionUnderTest.createItem(basedOn: SystemItem(), fields: [.filename, .contents], contents: contents, options: [.mayAlreadyExist],
                                          request: NSFileProviderRequest(), completionHandler: create.complete)
        await fulfillment(of: [create.done], timeout: 3)
        let modify = WriteResult(self, "modify")
        _ = extensionUnderTest.modifyItem(try XCTUnwrap(Item(dictionary: MockBackend.file("doc"))), baseVersion: version,
                                          changedFields: [.contents, .tagData], contents: contents, options: [], request: NSFileProviderRequest(),
                                          completionHandler: modify.complete)
        await fulfillment(of: [modify.done], timeout: 3)
        let delete: Error? = await withCheckedContinuation { continuation in
            _ = extensionUnderTest.deleteItem(identifier: NSFileProviderItemIdentifier("doc"), baseVersion: version, options: [.recursive],
                                              request: NSFileProviderRequest()) { continuation.resume(returning: $0) }
        }

        XCTAssertNil(create.error)
        XCTAssertEqual(create.item?.itemIdentifier.rawValue, "server-id")
        XCTAssertEqual(created.dictionary as NSDictionary?, Item.dictionary(of: SystemItem()) as NSDictionary, "the template, every value intact")
        XCTAssertEqual(created.fields, NSFileProviderItemFields([.filename, .contents]).rawValue)
        XCTAssertEqual(created.options, NSFileProviderCreateItemOptions.mayAlreadyExist.rawValue)
        XCTAssertNotNil(UUID(uuidString: created.transferId ?? ""))
        XCTAssertTrue(created.handleIsRegularFile, "the descriptor crosses as a regular file")
        XCTAssertEqual(created.handleAccessMode, O_RDONLY)
        XCTAssertEqual(created.bytes, Data("over the wire".utf8))

        XCTAssertNil(modify.error)
        XCTAssertTrue(modify.shouldFetchContent)
        XCTAssertEqual(modified.dictionary as NSDictionary?, MockBackend.file("doc") as NSDictionary)
        XCTAssertEqual(modified.baseVersion as NSDictionary?, Item.dictionary(of: version) as NSDictionary)
        XCTAssertEqual(modified.fields, NSFileProviderItemFields([.contents, .tagData]).rawValue)
        XCTAssertEqual(modified.bytes, Data("over the wire".utf8))

        assertError(delete, NSFileProviderErrorDomain, NSFileProviderError.Code.deletionRejected.rawValue)
        XCTAssertEqual((delete?.nsError.userInfo[NSFileProviderErrorItemKey] as? NSFileProviderItem)?.itemIdentifier.rawValue, "doc")
        XCTAssertEqual(deleted.identifier, "doc")
        XCTAssertEqual(deleted.baseVersion as NSDictionary?, Item.dictionary(of: version) as NSDictionary)
        XCTAssertEqual(deleted.options, NSFileProviderDeleteItemOptions.recursive.rawValue)
        XCTAssertEqual(backend.calls, ["hello", "createItem", "modifyItem", "deleteItem"])
    }
}
