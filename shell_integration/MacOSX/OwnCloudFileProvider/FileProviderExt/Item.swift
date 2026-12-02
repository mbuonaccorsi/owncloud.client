// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import UniformTypeIdentifiers

/// An item as the client app describes it: an item dictionary with the keys of
/// OCFileProviderKeys.h.
///
/// Capabilities and content policy are the SDK's raw values and pass through
/// unchanged; the versions are the app's opaque blobs. A pinned item ("always keep
/// downloaded") carries the pinned badge, and says so in its userInfo for the
/// activation rules of the Finder actions (CustomAction, Info.plist).
final class Item: NSObject, NSFileProviderItem, NSFileProviderItemDecorating {
    let itemIdentifier: NSFileProviderItemIdentifier
    let parentItemIdentifier: NSFileProviderItemIdentifier
    let filename: String
    let contentType: UTType
    let capabilities: NSFileProviderItemCapabilities
    let itemVersion: NSFileProviderItemVersion
    /// nil for directories.
    let documentSize: NSNumber?
    let contentModificationDate: Date?
    let isShared: Bool
    let contentPolicy: NSFileProviderContentPolicy
    /// "Always keep downloaded": the pinned badge, and userInfo[pinnedUserInfoKey].
    let isPinned: Bool
    let isDirectory: Bool

    /// nil when the dictionary lacks the identifier, the parent or the file name.
    init?(dictionary: [AnyHashable: Any]) {
        guard let identifier = dictionary[OCFPItemIdKey] as? String, !identifier.isEmpty,
              let parent = dictionary[OCFPItemParentIdKey] as? String, !parent.isEmpty,
              let filename = dictionary[OCFPItemFilenameKey] as? String
        else {
            return nil
        }
        let isDirectory = (dictionary[OCFPItemIsDirKey] as? NSNumber)?.boolValue ?? false

        itemIdentifier = NSFileProviderItemIdentifier(identifier)
        parentItemIdentifier = NSFileProviderItemIdentifier(parent)
        self.filename = filename
        self.isDirectory = isDirectory
        // a directory is a folder whatever its name (Talk.key too): the server keeps no packages
        contentType = isDirectory ? .folder : Self.contentType(forFilename: filename)
        // without capabilities: read only
        capabilities = NSFileProviderItemCapabilities(
            rawValue: (dictionary[OCFPItemCapabilitiesKey] as? NSNumber)?.uintValue ?? NSFileProviderItemCapabilities.allowsReading.rawValue)
        itemVersion = NSFileProviderItemVersion(contentVersion: dictionary[OCFPItemContentVersionKey] as? Data ?? Data(),
                                                metadataVersion: dictionary[OCFPItemMetadataVersionKey] as? Data ?? Data())
        documentSize = isDirectory ? nil : NSNumber(value: (dictionary[OCFPItemSizeKey] as? NSNumber)?.int64Value ?? 0)
        contentModificationDate = (dictionary[OCFPItemMtimeKey] as? NSNumber).map { Date(timeIntervalSince1970: $0.doubleValue) }
        isShared = (dictionary[OCFPItemSharedKey] as? NSNumber)?.boolValue ?? false
        contentPolicy = Self.contentPolicy(rawValue: (dictionary[OCFPItemContentPolicyKey] as? NSNumber)?.intValue)
        isPinned = (dictionary[OCFPItemPinnedKey] as? NSNumber)?.boolValue ?? false
        super.init()
    }

    // MARK: Pinning

    /// The identifier of the pinned badge is "<extension bundle id>" + this (Info.plist NSFileProviderDecorations).
    static let pinnedDecorationSuffix = ".pinned"
    /// The pinned badge of this extension.
    static let pinnedDecoration = NSFileProviderItemDecorationIdentifier(rawValue: (Bundle.main.bundleIdentifier ?? "") + pinnedDecorationSuffix)
    /// The userInfo key the actions' activation rules read ($fileproviderItem.userInfo.pinned).
    static let pinnedUserInfoKey = "pinned"

    /// The pinned badge for a pinned item, none otherwise.
    var decorations: [NSFileProviderItemDecorationIdentifier]? {
        isPinned ? [Self.pinnedDecoration] : nil
    }

    /// Always carries pinnedUserInfoKey, so that a rule can tell "not pinned" from "unknown".
    var userInfo: [AnyHashable: Any]? {
        [Self.pinnedUserInfoKey: isPinned]
    }

    /// An item of the system (a createItem template, a modifyItem item) as an item dictionary for the app,
    /// with the keys and value types init(dictionary:) reads.
    ///
    /// Identifier, parent, name, type and size are always present (size 0 for directories and when
    /// unknown); the other keys only when the item has a value for them. A directory is a folder or a
    /// package (anything conforming to public.directory). mtime is whole seconds, rounded down.
    static func dictionary(of item: NSFileProviderItem) -> [String: Any] {
        let isDirectory = item.contentType.map { $0.conforms(to: .directory) } ?? false
        var dictionary: [String: Any] = [
            OCFPItemIdKey: item.itemIdentifier.rawValue,
            OCFPItemParentIdKey: item.parentItemIdentifier.rawValue,
            OCFPItemFilenameKey: item.filename,
            OCFPItemIsDirKey: NSNumber(value: isDirectory),
            OCFPItemSizeKey: NSNumber(value: isDirectory ? 0 : (item.documentSize ?? nil)?.int64Value ?? 0),
        ]
        if let date = item.contentModificationDate ?? nil {
            dictionary[OCFPItemMtimeKey] = NSNumber(value: Int64(date.timeIntervalSince1970.rounded(.down)))
        }
        if let version = item.itemVersion {
            dictionary[OCFPItemContentVersionKey] = version.contentVersion
            dictionary[OCFPItemMetadataVersionKey] = version.metadataVersion
        }
        if let capabilities = item.capabilities {
            dictionary[OCFPItemCapabilitiesKey] = NSNumber(value: capabilities.rawValue)
        }
        if let isShared = item.isShared {
            dictionary[OCFPItemSharedKey] = NSNumber(value: isShared)
        }
        if let contentPolicy = item.contentPolicy {
            dictionary[OCFPItemContentPolicyKey] = NSNumber(value: contentPolicy.rawValue)
        }
        if let item = item as? Item {
            dictionary[OCFPItemPinnedKey] = NSNumber(value: item.isPinned)
        }
        return dictionary
    }

    /// A modify or delete's base version as the app's baseVersion dictionary.
    static func dictionary(of baseVersion: NSFileProviderItemVersion) -> [String: Any] {
        [
            OCFPBaseVersionContentVersionKey: baseVersion.contentVersion,
            OCFPBaseVersionMetadataVersionKey: baseVersion.metadataVersion,
        ]
    }

    /// The SDK value with that raw value; inherited for none or one the SDK doesn't define.
    static func contentPolicy(rawValue: Int?) -> NSFileProviderContentPolicy {
        // a non-frozen enum: init(rawValue:) accepts any value
        switch rawValue.flatMap(NSFileProviderContentPolicy.init(rawValue:)) {
        case .some(let policy) where [.inherited, .downloadLazily, .downloadLazilyAndEvictOnRemoteUpdate, .downloadEagerlyAndKeepDownloaded].contains(policy):
            return policy
        default:
            return .inherited
        }
    }

    /// By the file name's extension; plain data without one or for an unknown one.
    static func contentType(forFilename filename: String) -> UTType {
        let pathExtension = (filename as NSString).pathExtension
        guard !pathExtension.isEmpty else {
            return .data
        }
        return UTType(filenameExtension: pathExtension) ?? .data
    }

    override var description: String {
        "Item(\(itemIdentifier.rawValue) in \(parentItemIdentifier.rawValue), \(isDirectory ? "dir" : "file"))"
    }
}
