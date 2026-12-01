// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import UniformTypeIdentifiers
import XCTest

final class ItemTests: XCTestCase {
    func testFileFromDictionary() throws {
        let caps = OCFPCapability.allowsReading.rawValue | OCFPCapability.allowsWriting.rawValue | OCFPCapability.allowsRenaming.rawValue
            | OCFPCapability.allowsReparenting.rawValue | OCFPCapability.allowsDeleting.rawValue | OCFPCapability.allowsEvicting.rawValue
        let item = try XCTUnwrap(Item(dictionary: [
            OCFPItemIdKey: "00000042ocabc",
            OCFPItemParentIdKey: "00000001ocroot",
            OCFPItemFilenameKey: "Report.pdf",
            OCFPItemIsDirKey: false,
            OCFPItemSizeKey: NSNumber(value: Int64(5_000_000_000)),
            OCFPItemMtimeKey: NSNumber(value: 1_700_000_123),
            OCFPItemContentVersionKey: Data("SHA1:abc".utf8),
            OCFPItemMetadataVersionKey: Data("\"etag\":3".utf8),
            OCFPItemCapabilitiesKey: NSNumber(value: caps),
            OCFPItemSharedKey: true,
            OCFPItemContentPolicyKey: NSNumber(value: OCFPContentPolicy.eagerKeep.rawValue),
            OCFPItemPinnedKey: true,
        ]))

        XCTAssertEqual(item.itemIdentifier.rawValue, "00000042ocabc")
        XCTAssertEqual(item.parentItemIdentifier.rawValue, "00000001ocroot")
        XCTAssertEqual(item.filename, "Report.pdf")
        XCTAssertFalse(item.isDirectory)
        XCTAssertEqual(item.contentType, .pdf)
        XCTAssertEqual(item.documentSize?.int64Value, 5_000_000_000, "sizes beyond 4 GB survive")
        XCTAssertEqual(item.contentModificationDate, Date(timeIntervalSince1970: 1_700_000_123))
        XCTAssertEqual(item.itemVersion.contentVersion, Data("SHA1:abc".utf8))
        XCTAssertEqual(item.itemVersion.metadataVersion, Data("\"etag\":3".utf8))
        XCTAssertEqual(item.capabilities.rawValue, caps)
        XCTAssertTrue(item.isShared)
        XCTAssertEqual(item.contentPolicy, .downloadEagerlyAndKeepDownloaded)
        XCTAssertTrue(item.isPinned)
    }

    func testDirectoryHasNoSizeAndIsAFolder() throws {
        let item = try XCTUnwrap(Item(dictionary: [
            OCFPItemIdKey: "dir",
            OCFPItemParentIdKey: OCFPRootContainerId,
            OCFPItemFilenameKey: "Photos.app",
            OCFPItemIsDirKey: true,
            OCFPItemSizeKey: NSNumber(value: 4096),
            OCFPItemContentVersionKey: Data("d".utf8),
            OCFPItemMetadataVersionKey: Data("d:0".utf8),
        ]))

        XCTAssertTrue(item.isDirectory)
        XCTAssertNil(item.documentSize)
        XCTAssertEqual(item.contentType, .folder, "a folder whatever its name says")
        XCTAssertEqual(item.parentItemIdentifier, .rootContainer)
    }

    func testCapabilitiesPassThroughAsRawValues() throws {
        // every bit, including those the SDK declares but we never set
        for raw in [UInt(0), 1, 2, 4, 8, 16, 32, 64, 128, 0xFF, 0b0100_0001] {
            var dictionary = MockBackend.file("x")
            dictionary[OCFPItemCapabilitiesKey] = NSNumber(value: raw)
            let item = try XCTUnwrap(Item(dictionary: dictionary))
            XCTAssertEqual(item.capabilities.rawValue, raw)
        }
        XCTAssertEqual(OCFPCapability.allowsReading.rawValue, NSFileProviderItemCapabilities.allowsReading.rawValue)
        XCTAssertEqual(OCFPCapability.allowsWriting.rawValue, NSFileProviderItemCapabilities.allowsWriting.rawValue)
        XCTAssertEqual(OCFPCapability.allowsReparenting.rawValue, NSFileProviderItemCapabilities.allowsReparenting.rawValue)
        XCTAssertEqual(OCFPCapability.allowsRenaming.rawValue, NSFileProviderItemCapabilities.allowsRenaming.rawValue)
        XCTAssertEqual(OCFPCapability.allowsTrashing.rawValue, NSFileProviderItemCapabilities.allowsTrashing.rawValue)
        XCTAssertEqual(OCFPCapability.allowsDeleting.rawValue, NSFileProviderItemCapabilities.allowsDeleting.rawValue)
        XCTAssertEqual(OCFPCapability.allowsEvicting.rawValue, 1 << 6, "NSFileProviderItemCapabilities.allowsEvicting (deprecated)")
        XCTAssertEqual(OCFPCapability.allowsExcludingFromSync.rawValue, NSFileProviderItemCapabilities.allowsExcludingFromSync.rawValue)
        XCTAssertEqual(OCFPCapability.allowsAddingSubItems.rawValue, NSFileProviderItemCapabilities.allowsAddingSubItems.rawValue)
        XCTAssertEqual(OCFPCapability.allowsContentEnumerating.rawValue, NSFileProviderItemCapabilities.allowsContentEnumerating.rawValue)
    }

    func testContentPolicyPassesThroughAsRawValues() throws {
        let expected: [(OCFPContentPolicy, NSFileProviderContentPolicy)] = [
            (.inherited, .inherited),
            (.lazy, .downloadLazily),
            (.lazyEvictOnRemoteUpdate, .downloadLazilyAndEvictOnRemoteUpdate),
            (.eagerKeep, .downloadEagerlyAndKeepDownloaded),
        ]
        for (ours, sdk) in expected {
            XCTAssertEqual(ours.rawValue, sdk.rawValue)
            var dictionary = MockBackend.file("x")
            dictionary[OCFPItemContentPolicyKey] = NSNumber(value: ours.rawValue)
            XCTAssertEqual(try XCTUnwrap(Item(dictionary: dictionary)).contentPolicy, sdk)
        }
    }

    func testMissingOptionalKeysGetSafeDefaults() throws {
        let item = try XCTUnwrap(Item(dictionary: [
            OCFPItemIdKey: "x",
            OCFPItemParentIdKey: "p",
            OCFPItemFilenameKey: "README",
        ]))
        XCTAssertFalse(item.isDirectory)
        XCTAssertEqual(item.documentSize?.int64Value, 0)
        XCTAssertNil(item.contentModificationDate)
        XCTAssertEqual(item.itemVersion.contentVersion, Data())
        XCTAssertEqual(item.itemVersion.metadataVersion, Data())
        XCTAssertEqual(item.capabilities, .allowsReading, "read only without capabilities")
        XCTAssertEqual(item.contentPolicy, .inherited)
        XCTAssertFalse(item.isShared)
        XCTAssertFalse(item.isPinned)
        XCTAssertEqual(item.contentType, .data, "no extension: plain data")
    }

    func testUnknownContentPolicyFallsBackToInherited() throws {
        var dictionary = MockBackend.file("x")
        dictionary[OCFPItemContentPolicyKey] = NSNumber(value: 99)
        XCTAssertEqual(try XCTUnwrap(Item(dictionary: dictionary)).contentPolicy, .inherited)
    }

    func testRequiredKeys() {
        for key in [OCFPItemIdKey, OCFPItemParentIdKey, OCFPItemFilenameKey] {
            var dictionary = MockBackend.file("x")
            dictionary.removeValue(forKey: key)
            XCTAssertNil(Item(dictionary: dictionary), "without \(key)")
        }
        var emptyId = MockBackend.file("x")
        emptyId[OCFPItemIdKey] = ""
        XCTAssertNil(Item(dictionary: emptyId))
        var wrongType = MockBackend.file("x")
        wrongType[OCFPItemIdKey] = NSNumber(value: 1)
        XCTAssertNil(Item(dictionary: wrongType))
    }

    func testContentTypeByExtension() {
        XCTAssertEqual(Item.contentType(forFilename: "a.txt"), .plainText)
        XCTAssertEqual(Item.contentType(forFilename: "photo.JPG"), .jpeg)
        XCTAssertEqual(Item.contentType(forFilename: "archive.tar.gz"), UTType(filenameExtension: "gz"))
        XCTAssertEqual(Item.contentType(forFilename: ".hidden"), .data)
        XCTAssertTrue(Item.contentType(forFilename: "x.someunknownextension").conforms(to: .data))
    }

    func testRootAndWorkingSetIdentifiersAreTheSDKRawValues() {
        XCTAssertEqual(NSFileProviderItemIdentifier.rootContainer.rawValue, OCFPRootContainerId)
        XCTAssertEqual(NSFileProviderItemIdentifier.workingSet.rawValue, OCFPWorkingSetContainerId)
    }
}
