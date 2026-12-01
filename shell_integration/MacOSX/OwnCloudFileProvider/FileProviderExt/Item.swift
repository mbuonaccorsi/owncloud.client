// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import UniformTypeIdentifiers

/// An item as the client app describes it: an item dictionary with the keys of
/// OCFileProviderKeys.h.
///
/// Capabilities and content policy are the SDK's raw values and pass through
/// unchanged; the versions are the app's opaque blobs.
final class Item: NSObject, NSFileProviderItem {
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
    /// "Always keep downloaded"; surfaced by the decorations (later).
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
