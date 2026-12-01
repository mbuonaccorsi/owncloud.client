// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

final class ExtensionTests: XCTestCase {
    private func makeExtension(_ backend: MockBackend = MockBackend()) async throws -> FileProviderExtension {
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let directory = try makeTemporaryDirectory(self)
        return FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                     configuration: makeConfiguration(), backend: connection,
                                     temporaryDirectory: { directory }, terminate: { _ in XCTFail("terminated") })
    }

    // MARK: Configuration

    private func makeBundle(_ info: [String: Any]) throws -> Bundle {
        let root = try makeTemporaryDirectory(self).appendingPathComponent("Test.appex", isDirectory: true)
        let contents = root.appendingPathComponent("Contents", isDirectory: true)
        try FileManager.default.createDirectory(at: contents, withIntermediateDirectories: true)
        let plist = try PropertyListSerialization.data(fromPropertyList: info, format: .xml, options: 0)
        try plist.write(to: contents.appendingPathComponent("Info.plist"))
        return try XCTUnwrap(Bundle(url: root))
    }

    func testConfigurationFromTheBundle() throws {
        let bundle = try makeBundle([
            "CFBundleIdentifier": "com.example.client.FileProviderExt",
            "OCFPAppBundleIdentifier": "com.example.client",
            "OCFPTeamIdentifier": "ABCDE12345",
            "NSExtension": ["NSExtensionFileProviderDocumentGroup": "ABCDE12345.com.example.client"],
        ])
        let configuration = ExtensionConfiguration(bundle: bundle)

        XCTAssertEqual(configuration.extensionBundleIdentifier, "com.example.client.FileProviderExt")
        XCTAssertEqual(configuration.appBundleIdentifier, "com.example.client")
        XCTAssertEqual(configuration.teamIdentifier, "ABCDE12345")
        XCTAssertEqual(configuration.documentGroup, "ABCDE12345.com.example.client")
        XCTAssertEqual(OCFPBellName(configuration.documentGroup), "ABCDE12345.com.example.client.fileprovider.wants-backend")
    }

    func testMissingOrUnexpandedSettingsAreEmpty() throws {
        let bundle = try makeBundle([
            "CFBundleIdentifier": "com.example.client.FileProviderExt",
            "OCFPTeamIdentifier": "$(OC_FP_PEER_TEAM_ID)",
        ])
        let configuration = ExtensionConfiguration(bundle: bundle)

        XCTAssertEqual(configuration.appBundleIdentifier, "")
        XCTAssertEqual(configuration.teamIdentifier, "", "an unexpanded build setting is no team")
        XCTAssertEqual(configuration.documentGroup, "")
    }

    // MARK: Reading

    func testItemForIdentifier() async throws {
        let backend = MockBackend()
        let ext = try await makeExtension(backend)

        let replied = expectation(description: "item")
        var item: NSFileProviderItem?
        _ = ext.item(for: NSFileProviderItemIdentifier("abc"), request: NSFileProviderRequest()) { result, error in
            XCTAssertNil(error)
            item = result
            replied.fulfill()
        }
        await fulfillment(of: [replied], timeout: 2)

        XCTAssertEqual(item?.itemIdentifier.rawValue, "abc")
        XCTAssertEqual(item?.filename, "abc.txt")
        XCTAssertEqual(backend.calls, ["hello", "item"])
    }

    func testItemForTheRootIsAskedByRawValue() async throws {
        let backend = MockBackend()
        var asked: String?
        backend.item = { identifier, reply in
            asked = identifier
            reply([OCFPItemIdKey: OCFPRootContainerId, OCFPItemParentIdKey: OCFPRootContainerId, OCFPItemFilenameKey: "Test", OCFPItemIsDirKey: true], nil)
        }
        let ext = try await makeExtension(backend)

        let replied = expectation(description: "item")
        var item: NSFileProviderItem?
        _ = ext.item(for: .rootContainer, request: NSFileProviderRequest()) { result, _ in
            item = result
            replied.fulfill()
        }
        await fulfillment(of: [replied], timeout: 2)

        XCTAssertEqual(asked, OCFPRootContainerId)
        XCTAssertEqual(item?.itemIdentifier, .rootContainer)
        XCTAssertEqual(item?.contentType, .folder)
    }

    func testItemErrorsAreMapped() async throws {
        let backend = MockBackend()
        backend.item = { _, reply in reply(nil, MockBackend.error(.noSuchItem)) }
        let ext = try await makeExtension(backend)

        let replied = expectation(description: "item")
        var failure: Error?
        _ = ext.item(for: NSFileProviderItemIdentifier("gone"), request: NSFileProviderRequest()) { item, error in
            XCTAssertNil(item)
            failure = error
            replied.fulfill()
        }
        await fulfillment(of: [replied], timeout: 2)

        assertError(failure, NSFileProviderErrorDomain, NSFileProviderError.Code.noSuchItem.rawValue)
    }

    func testEnumerators() async throws {
        let ext = try await makeExtension()

        XCTAssertTrue(try ext.enumerator(for: .trashContainer, request: NSFileProviderRequest()) is EmptyEnumerator)
        let root = try XCTUnwrap(try ext.enumerator(for: .rootContainer, request: NSFileProviderRequest()) as? Enumerator)
        XCTAssertEqual(root.container, .rootContainer)
        let workingSet = try XCTUnwrap(try ext.enumerator(for: .workingSet, request: NSFileProviderRequest()) as? Enumerator)
        XCTAssertEqual(workingSet.container, .workingSet)
        let folder = try XCTUnwrap(try ext.enumerator(for: NSFileProviderItemIdentifier("f"), request: NSFileProviderRequest()) as? Enumerator)
        XCTAssertEqual(folder.container.rawValue, "f")
    }

    func testMaterializedItemsDidChangeCompletes() async throws {
        let backend = MockBackend()
        let ext = try await makeExtension(backend)

        let done = expectation(description: "completed")
        ext.materializedItemsDidChange { done.fulfill() }
        await fulfillment(of: [done], timeout: 1)
        XCTAssertEqual(backend.calls, ["hello"], "nothing beyond the greeting")
    }

    // MARK: Writing is refused locally

    func testWritesFailLocallyWithoutReachingTheApp() async throws {
        let backend = MockBackend()
        let ext = try await makeExtension(backend)
        let template = try XCTUnwrap(Item(dictionary: MockBackend.file("new")))
        let version = NSFileProviderItemVersion(contentVersion: Data("c".utf8), metadataVersion: Data("m".utf8))
        let noPermission = CocoaError.Code.fileWriteNoPermission.rawValue

        let created = expectation(description: "create")
        _ = ext.createItem(basedOn: template, fields: [.contents, .filename], contents: nil, request: NSFileProviderRequest()) { item, remaining, fetch, error in
            XCTAssertNil(item)
            XCTAssertEqual(remaining, [])
            XCTAssertFalse(fetch)
            assertError(error, NSCocoaErrorDomain, noPermission)
            created.fulfill()
        }
        var modifications: [XCTestExpectation] = []
        // anything beyond the discarded fields, alone or mixed with them
        for fields: NSFileProviderItemFields in [.contents, .filename, .parentItemIdentifier, .contentModificationDate, [.lastUsedDate, .filename],
                                                 [.tagData, .contents]] {
            let modified = expectation(description: "modify \(fields.rawValue)")
            modifications.append(modified)
            _ = ext.modifyItem(template, baseVersion: version, changedFields: fields, contents: nil, request: NSFileProviderRequest()) { item, _, _, error in
                XCTAssertNil(item)
                assertError(error, NSCocoaErrorDomain, noPermission)
                modified.fulfill()
            }
        }
        let deleted = expectation(description: "delete")
        _ = ext.deleteItem(identifier: template.itemIdentifier, baseVersion: version, request: NSFileProviderRequest()) { error in
            assertError(error, NSCocoaErrorDomain, noPermission)
            deleted.fulfill()
        }
        await fulfillment(of: [created, deleted] + modifications, timeout: 1)

        XCTAssertEqual(backend.calls, ["hello"], "nothing beyond the greeting")
    }

    // MARK: Metadata-only modifications succeed locally

    func testModifyingOnlyDiscardedFieldsSucceedsWithTheAppsItem() async throws {
        let backend = MockBackend()
        let ext = try await makeExtension(backend)
        // the system's view: a local change of the last-used date and the tags
        let local = try XCTUnwrap(Item(dictionary: MockBackend.file("doc", name: "Local.txt")))
        let version = NSFileProviderItemVersion(contentVersion: Data("c-doc".utf8), metadataVersion: Data("m-doc".utf8))

        let discarded: [NSFileProviderItemFields] = [.lastUsedDate, .tagData, .favoriteRank, .creationDate, .fileSystemFlags, .extendedAttributes,
                                                    .typeAndCreator, FileProviderExtension.discardedFields]
        for fields in discarded {
            let modified = expectation(description: "modify \(fields.rawValue)")
            var result: (NSFileProviderItem?, NSFileProviderItemFields, Bool, Error?)?
            _ = ext.modifyItem(local, baseVersion: version, changedFields: fields, contents: nil, request: NSFileProviderRequest()) {
                result = ($0, $1, $2, $3)
                modified.fulfill()
            }
            await fulfillment(of: [modified], timeout: 2)

            XCTAssertNil(result?.3, "fields \(fields.rawValue)")
            XCTAssertEqual(result?.0?.itemIdentifier.rawValue, "doc")
            XCTAssertEqual(result?.0?.filename, "doc.txt", "the item as the app has it")
            XCTAssertEqual(result?.1, [], "no fields remain")
            XCTAssertEqual(result?.2, false, "nothing to fetch")
        }
        XCTAssertEqual(backend.calls, ["hello"] + Array(repeating: "item", count: discarded.count), "only reads")
    }

    func testModifyingOnlyDiscardedFieldsReportsTheItemError() async throws {
        let backend = MockBackend()
        backend.item = { _, reply in reply(nil, MockBackend.error(.noSuchItem)) }
        let ext = try await makeExtension(backend)
        let local = try XCTUnwrap(Item(dictionary: MockBackend.file("gone")))

        let modified = expectation(description: "modify")
        var failure: Error?
        _ = ext.modifyItem(local, baseVersion: NSFileProviderItemVersion(contentVersion: Data(), metadataVersion: Data()),
                           changedFields: [.lastUsedDate], contents: nil, request: NSFileProviderRequest()) { item, _, _, error in
            XCTAssertNil(item)
            failure = error
            modified.fulfill()
        }
        await fulfillment(of: [modified], timeout: 2)

        assertError(failure, NSFileProviderErrorDomain, NSFileProviderError.Code.noSuchItem.rawValue)
    }

    func testDiscardedFieldsAreExactlyTheMetadataTheBackendDiscards() {
        XCTAssertEqual(FileProviderExtension.discardedFields,
                       [.lastUsedDate, .tagData, .favoriteRank, .creationDate, .fileSystemFlags, .extendedAttributes, .typeAndCreator])
        XCTAssertTrue(FileProviderExtension.discardedFields.isDisjoint(with: [.contents, .filename, .parentItemIdentifier, .contentModificationDate]))
    }
}

final class SharedHeaderTests: XCTestCase {
    func testSharedHeadersAreVisible() {
        XCTAssertEqual(OCFP_PROTOCOL_VERSION, 1)
        XCTAssertEqual(OCFPErrorDomain, "OCFPErrorDomain")
        XCTAssertEqual(OCFPServiceName("com.example.FileProviderExt"), "com.example.FileProviderExt.backend")
        XCTAssertEqual(OCFPBellName("TEAM.com.example"), "TEAM.com.example.fileprovider.wants-backend")
    }

    private func selectors(of proto: Protocol) -> Set<String> {
        var count: UInt32 = 0
        guard let methods = protocol_copyMethodDescriptionList(proto, true, true, &count) else {
            return []
        }
        defer { free(methods) }
        return Set((0 ..< Int(count)).compactMap { methods[$0].name.map(NSStringFromSelector) })
    }

    /// A new protocol method must be looked at here: does it carry a collection that needs its classes listed?
    func testTheInterfacesCoverEveryProtocolSelector() {
        XCTAssertEqual(selectors(of: OCFPBackendProtocol.self), [
            "helloWithProtocolVersion:domainIdentifier:reply:",
            "itemForIdentifier:reply:",
            "enumerateItemsInContainer:page:reply:",
            "currentSyncAnchorForContainer:reply:",
            "enumerateChangesInContainer:fromAnchor:limit:reply:",
            "fetchContentsForIdentifier:requestedVersion:destination:transferId:reply:",
            "createItemFromTemplate:fields:contents:options:transferId:reply:",
            "modifyItem:baseVersion:changedFields:contents:options:transferId:reply:",
            "deleteItemWithIdentifier:baseVersion:options:reply:",
            "cancelTransfer:",
            "materializedItemsChanged:isLastBatch:reply:",
            "performActionWithIdentifier:onItemsWithIdentifiers:reply:",
        ])
        XCTAssertEqual(selectors(of: OCFPExtensionProtocol.self), [
            "transferProgressForTransferId:completed:total:",
            "terminateWithReason:",
            "pingWithReply:",
        ])
        XCTAssertEqual(NSStringFromProtocol(OCFPBackendInterface().protocol), "OCFPBackendProtocol")
        XCTAssertEqual(NSStringFromProtocol(OCFPExtensionInterface().protocol), "OCFPExtensionProtocol")
    }

    /// The same whitelist as the client's adapter (xpcbackendadapter_mac.mm).
    func testTheBackendInterfaceListsTheClassesInsideCollections() {
        let interface = OCFPBackendInterface()
        let items: Set<AnyHashable> = [NSArray.self, NSDictionary.self, NSString.self, NSNumber.self, NSData.self].map { ObjectIdentifier($0) }
            .reduce(into: Set<AnyHashable>()) { $0.insert($1) }
        let identifiers: Set<AnyHashable> = [NSArray.self, NSString.self].map { ObjectIdentifier($0) }
            .reduce(into: Set<AnyHashable>()) { $0.insert($1) }

        func classes(_ selector: Selector, _ index: Int, ofReply: Bool) -> Set<AnyHashable> {
            Set(interface.classes(for: selector, argumentIndex: index, ofReply: ofReply).compactMap { ($0 as? AnyClass).map { ObjectIdentifier($0) } })
        }

        XCTAssertEqual(classes(#selector(OCFPBackendProtocol.enumerateItems(inContainer:page:reply:)), 0, ofReply: true), items)
        XCTAssertEqual(classes(#selector(OCFPBackendProtocol.enumerateChanges(inContainer:fromAnchor:limit:reply:)), 0, ofReply: true), items)
        XCTAssertEqual(classes(#selector(OCFPBackendProtocol.enumerateChanges(inContainer:fromAnchor:limit:reply:)), 1, ofReply: true), identifiers)
        XCTAssertEqual(classes(#selector(OCFPBackendProtocol.materializedItemsChanged(_:isLastBatch:reply:)), 0, ofReply: false), identifiers)
        XCTAssertEqual(classes(#selector(OCFPBackendProtocol.performAction(withIdentifier:onItemsWithIdentifiers:reply:)), 1, ofReply: false), identifiers)
    }
}
