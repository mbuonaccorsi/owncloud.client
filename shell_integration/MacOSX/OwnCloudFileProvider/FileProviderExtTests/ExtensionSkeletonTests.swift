// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

// This bundle compiles the extension's sources itself (no host app), so their
// types are used directly, without an import.
final class ExtensionSkeletonTests: XCTestCase {
    func testSharedHeadersAreVisible() {
        XCTAssertEqual(OCFP_PROTOCOL_VERSION, 1)
        XCTAssertEqual(OCFPErrorDomain, "OCFPErrorDomain")
        XCTAssertEqual(OCFPServiceName("com.example.FileProviderExt"), "com.example.FileProviderExt.backend")
        // NSXPCInterface rejects protocols it cannot carry
        XCTAssertNotNil(NSXPCInterface(with: OCFPBackendProtocol.self))
        XCTAssertNotNil(NSXPCInterface(with: OCFPExtensionProtocol.self))
    }

    func testRequestsFailWithServerUnreachable() {
        let domain = NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier("test"), displayName: "Test")
        let ext = FileProviderExtension(domain: domain)

        let replied = expectation(description: "item(for:) replied")
        _ = ext.item(for: .rootContainer, request: NSFileProviderRequest()) { item, error in
            XCTAssertNil(item)
            XCTAssertEqual((error as NSError?)?.domain, NSFileProviderErrorDomain)
            XCTAssertEqual((error as NSError?)?.code, NSFileProviderError.serverUnreachable.rawValue)
            replied.fulfill()
        }
        wait(for: [replied], timeout: 1)

        XCTAssertThrowsError(try ext.enumerator(for: .rootContainer, request: NSFileProviderRequest()))
        ext.invalidate()
    }
}
