// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

final class ErrorMappingTests: XCTestCase {
    private func provider(_ code: NSFileProviderError.Code) -> (String, Int) {
        (NSFileProviderErrorDomain, code.rawValue)
    }

    private func cocoa(_ code: CocoaError.Code) -> (String, Int) {
        (NSCocoaErrorDomain, code.rawValue)
    }

    /// The whole table: every OCFPErrorCode.
    func testEveryCodeMaps() {
        // outside a modifyItem with failOnConflict
        let versionConflict = provider(.cannotSynchronize)
        let table: [(OCFPErrorCode, (String, Int))] = [
            (.noSuchItem, provider(.noSuchItem)),
            (.serverUnreachable, provider(.serverUnreachable)),
            (.notAuthenticated, provider(.notAuthenticated)),
            (.syncAnchorExpired, provider(.syncAnchorExpired)),
            (.pageExpired, provider(.pageExpired)),
            (.filenameCollision, provider(.filenameCollision)),
            (.insufficientQuota, provider(.insufficientQuota)),
            (.cannotSynchronize, provider(.cannotSynchronize)),
            (.excludedFromSync, provider(.excludedFromSync)),
            (.deletionRejected, provider(.deletionRejected)),
            (.versionConflict, versionConflict),
            (.notPermitted, cocoa(.fileWriteNoPermission)),
            (.unsupported, cocoa(.featureUnsupported)),
            (.cancelled, cocoa(.userCancelled)),
            (.directoryNotEmpty, provider(.directoryNotEmpty)),
        ]
        XCTAssertEqual(table.count, 15, "one row per OCFPErrorCode")
        XCTAssertEqual(Set(table.map { $0.0.rawValue }), Set(1 ... 15))

        for (code, (domain, expected)) in table {
            let backendError = MockBackend.error(code, "message \(code.rawValue)")
            let mapped = ErrorMapping.fileProviderError(backendError)
            XCTAssertEqual(mapped.nsError.domain, domain, "code \(code.rawValue)")
            XCTAssertEqual(mapped.nsError.code, expected, "code \(code.rawValue)")
            XCTAssertEqual(mapped.nsError.localizedDescription, "message \(code.rawValue)", "keeps the message of code \(code.rawValue)")
            XCTAssertEqual(mapped.nsError.userInfo[NSUnderlyingErrorKey] as? NSError, backendError, "keeps the original of code \(code.rawValue)")

            let local = ErrorMapping.fileProviderError(code: code)
            XCTAssertEqual(local.nsError.domain, domain, "local code \(code.rawValue)")
            XCTAssertEqual(local.nsError.code, expected, "local code \(code.rawValue)")
        }
    }

    func testVersionConflictOfAModifyFailingOnConflict() {
        let conflict = MockBackend.error(.versionConflict, "changed on the server")
        let expected: NSFileProviderError.Code
        if #available(macOS 26.0, *) {
            expected = .localVersionConflictingWithServer
        } else {
            expected = .cannotSynchronize
        }
        assertError(ErrorMapping.fileProviderError(conflict, modifyFailsOnConflict: true), NSFileProviderErrorDomain, expected.rawValue)
        assertError(ErrorMapping.fileProviderError(code: .versionConflict, modifyFailsOnConflict: true), NSFileProviderErrorDomain, expected.rawValue)
        assertError(ErrorMapping.fileProviderError(conflict), NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)
        // the hook changes nothing else
        assertError(ErrorMapping.fileProviderError(MockBackend.error(.noSuchItem), modifyFailsOnConflict: true),
                    NSFileProviderErrorDomain, NSFileProviderError.Code.noSuchItem.rawValue)
    }

    func testCollisionCarriesTheExistingItem() throws {
        let existing = MockBackend.file("existing", name: "Clash.txt")
        let mapped = ErrorMapping.fileProviderError(MockBackend.error(.filenameCollision, "exists", item: existing))

        assertError(mapped, NSFileProviderErrorDomain, NSFileProviderError.Code.filenameCollision.rawValue)
        let item = try XCTUnwrap(mapped.nsError.userInfo[NSFileProviderErrorItemKey] as? NSFileProviderItem)
        XCTAssertEqual(item.itemIdentifier.rawValue, "existing")
        XCTAssertEqual(item.filename, "Clash.txt")
        XCTAssertEqual(mapped.nsError.localizedDescription, "exists")
    }

    func testRejectedDeletionCarriesTheUpdatedItem() throws {
        let updated = MockBackend.file("kept")
        let mapped = ErrorMapping.fileProviderError(MockBackend.error(.deletionRejected, "rejected", item: updated))

        assertError(mapped, NSFileProviderErrorDomain, NSFileProviderError.Code.deletionRejected.rawValue)
        let item = try XCTUnwrap(mapped.nsError.userInfo[NSFileProviderErrorItemKey] as? NSFileProviderItem)
        XCTAssertEqual(item.itemIdentifier.rawValue, "kept")
        XCTAssertEqual(item.itemVersion?.contentVersion, Data("c-kept".utf8))
    }

    func testItemCarryingCodesWithoutAnItemStillMap() {
        assertError(ErrorMapping.fileProviderError(MockBackend.error(.filenameCollision)),
                    NSFileProviderErrorDomain, NSFileProviderError.Code.filenameCollision.rawValue)
        // an unusable item dictionary is ignored
        assertError(ErrorMapping.fileProviderError(MockBackend.error(.deletionRejected, item: ["id": "x"])),
                    NSFileProviderErrorDomain, NSFileProviderError.Code.deletionRejected.rawValue)
    }

    func testNoSuchItemNamesTheRequestedItem() {
        let mapped = ErrorMapping.fileProviderError(MockBackend.error(.noSuchItem), itemIdentifier: NSFileProviderItemIdentifier("gone"))
        assertError(mapped, NSFileProviderErrorDomain, NSFileProviderError.Code.noSuchItem.rawValue)
        XCTAssertEqual(mapped.nsError.userInfo[NSFileProviderErrorNonExistentItemIdentifierKey] as? String, "gone")
    }

    func testNoSuchItemNamesTheAppsMissingIdentifierFirst() {
        func error(_ missing: String?) -> NSError {
            var userInfo: [String: Any] = [NSLocalizedDescriptionKey: "gone"]
            userInfo[OCFPErrorMissingIdentifierKey] = missing
            return NSError(domain: OCFPErrorDomain, code: OCFPErrorCode.noSuchItem.rawValue, userInfo: userInfo)
        }
        let request = NSFileProviderItemIdentifier("the-file")
        let named = ErrorMapping.fileProviderError(error("the-folder"), itemIdentifier: request)
        XCTAssertEqual(named.nsError.userInfo[NSFileProviderErrorNonExistentItemIdentifierKey] as? String, "the-folder")
        let withoutRequest = ErrorMapping.fileProviderError(error("the-folder"))
        XCTAssertEqual(withoutRequest.nsError.userInfo[NSFileProviderErrorNonExistentItemIdentifierKey] as? String, "the-folder")
        let empty = ErrorMapping.fileProviderError(error(""), itemIdentifier: request)
        XCTAssertEqual(empty.nsError.userInfo[NSFileProviderErrorNonExistentItemIdentifierKey] as? String, "the-file", "an empty key is none")
        XCTAssertEqual(OCFPErrorMissingIdentifierKey, "OCFPErrorMissingIdentifierKey")
    }

    func testUnknownCodeIsCannotSynchronize() {
        let mapped = ErrorMapping.fileProviderError(NSError(domain: OCFPErrorDomain, code: 999))
        assertError(mapped, NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)
    }

    func testConnectionFailuresAreServerUnreachable() {
        for code in [NSXPCConnectionInterrupted, NSXPCConnectionInvalid, NSXPCConnectionReplyInvalid] {
            assertServerUnreachable(ErrorMapping.fileProviderError(NSError(domain: NSCocoaErrorDomain, code: code)))
        }
    }

    func testSystemErrorsPassThrough() {
        let providerError = NSError(domain: NSFileProviderErrorDomain, code: NSFileProviderError.Code.notAuthenticated.rawValue)
        XCTAssertEqual(ErrorMapping.fileProviderError(providerError).nsError, providerError)
        let fileError = NSError(domain: NSCocoaErrorDomain, code: CocoaError.Code.fileNoSuchFile.rawValue)
        XCTAssertEqual(ErrorMapping.fileProviderError(fileError).nsError, fileError)
    }

    func testForeignErrorsAreCannotSynchronize() {
        let mapped = ErrorMapping.fileProviderError(NSError(domain: NSPOSIXErrorDomain, code: Int(ENOSPC)))
        assertError(mapped, NSFileProviderErrorDomain, NSFileProviderError.Code.cannotSynchronize.rawValue)
        XCTAssertEqual((mapped.nsError.userInfo[NSUnderlyingErrorKey] as? NSError)?.domain, NSPOSIXErrorDomain)
    }
}
