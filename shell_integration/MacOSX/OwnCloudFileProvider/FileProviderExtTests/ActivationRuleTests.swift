// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

/// The activation rules of Info.plist on the selections Finder can hand them, and the badge only on pinned items.
final class ActivationRuleTests: XCTestCase {
    private func rules() throws -> (pin: NSPredicate, unpin: NSPredicate) {
        let plist = URL(fileURLWithPath: #filePath).deletingLastPathComponent().deletingLastPathComponent().appendingPathComponent("FileProviderExt/Info.plist")
        let info = try XCTUnwrap(try PropertyListSerialization.propertyList(from: Data(contentsOf: plist), format: nil) as? [String: Any])
        let actions = try XCTUnwrap((info["NSExtension"] as? [String: Any])?["NSExtensionFileProviderActions"] as? [[String: Any]])
        func rule(_ identifier: NSFileProviderExtensionActionIdentifier) throws -> NSPredicate {
            let entry = try XCTUnwrap(actions.first { $0["NSExtensionFileProviderActionIdentifier"] as? String == identifier.rawValue })
            return NSPredicate(format: try XCTUnwrap(entry["NSExtensionFileProviderActionActivationRule"] as? String))
        }
        return (try rule(CustomAction.pin), try rule(CustomAction.unpin))
    }

    private enum Entry {
        case pinned, unpinned
        case noFlag          // userInfo without the key
        case noUserInfo      // an item that has none
    }

    private func selection(_ entries: [Entry]) throws -> [String: Any] {
        ["fileproviderItems": try entries.map { entry -> [String: Any] in
            switch entry {
            case .pinned, .unpinned:
                var dictionary = MockBackend.file(UUID().uuidString)
                dictionary[OCFPItemPinnedKey] = entry == .pinned
                return ["userInfo": try XCTUnwrap(Item(dictionary: dictionary)).userInfo ?? [:]]
            case .noFlag:
                return ["userInfo": ["other": true]]
            case .noUserInfo:
                return [:]
            }
        }]
    }

    private func offered(_ entries: [Entry]) throws -> (pin: Bool, unpin: Bool) {
        let (pin, unpin) = try rules()
        let selected = try selection(entries)
        return (pin.evaluate(with: selected), unpin.evaluate(with: selected))
    }

    func testPinIsOfferedForAnythingNotPinnedAndUnpinOnlyForPinned() throws {
        let cases: [(String, [Entry], Bool, Bool)] = [
            ("one unpinned", [.unpinned], true, false),
            ("one pinned", [.pinned], false, true),
            ("all pinned", [.pinned, .pinned, .pinned], false, true),
            ("all unpinned", [.unpinned, .unpinned], true, false),
            ("pinned and unpinned", [.pinned, .unpinned], true, true),
            ("unpinned last of many pinned", [.pinned, .pinned, .pinned, .unpinned], true, true),
            ("pinned last of many unpinned", [.unpinned, .unpinned, .unpinned, .pinned], true, true),
            ("userInfo without the flag", [.noFlag], true, false),
            ("no userInfo", [.noUserInfo], true, false),
            ("pinned and one without the flag", [.pinned, .noFlag], true, true),
            ("pinned and one without userInfo", [.pinned, .noUserInfo], true, true),
            ("unpinned and one without the flag", [.unpinned, .noFlag], true, false),
            ("nothing selected", [], false, false),
        ]
        for (name, entries, pin, unpin) in cases {
            let result = try offered(entries)
            XCTAssertEqual(result.pin, pin, "\(name): pin")
            XCTAssertEqual(result.unpin, unpin, "\(name): unpin")
        }
    }

    func testOnlyAPinnedItemIsDecorated() throws {
        for isDirectory in [false, true] {
            for pinned in [false, true] {
                var dictionary = MockBackend.file("x")
                dictionary[OCFPItemIsDirKey] = isDirectory
                dictionary[OCFPItemPinnedKey] = pinned
                // the content policy does not make the badge: the flag does
                dictionary[OCFPItemContentPolicyKey] = NSNumber(value: (pinned ? OCFPContentPolicy.inherited : OCFPContentPolicy.eagerKeep).rawValue)
                let item = try XCTUnwrap(Item(dictionary: dictionary))
                XCTAssertEqual(item.decorations, pinned ? [Item.pinnedDecoration] : nil, "directory \(isDirectory), pinned \(pinned)")
                XCTAssertEqual(item.userInfo?[Item.pinnedUserInfoKey] as? Bool, pinned)
            }
        }
    }
}
