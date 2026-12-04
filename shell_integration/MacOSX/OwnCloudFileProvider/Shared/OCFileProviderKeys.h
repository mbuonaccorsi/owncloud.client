// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

/*
 * Constants shared by the File Provider extension (Swift, through its bridging
 * header) and the client's mac VFS plugin (Objective-C++).
 *
 * Plain Objective-C on Foundation only: no Qt, no FileProvider import. The C++
 * mirrors of these values live in src/plugins/vfs/mac/fptypes.h.
 */

#pragma once

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/// Version of OCFPBackendProtocol / OCFPExtensionProtocol, checked by hello.
#define OCFP_PROTOCOL_VERSION 1

#pragma mark - Names

/// The backend service is named `<extension bundle id>` + this suffix.
static NSString *const OCFPServiceNameSuffix = @".backend";

/// The extension posts the Darwin notification `<app group id>` + this suffix when it needs a backend connection.
static NSString *const OCFPBellNameSuffix = @".fileprovider.wants-backend";

/// Name of the backend service vended by the extension with the given bundle identifier.
NS_INLINE NSString *OCFPServiceName(NSString *extensionBundleIdentifier)
{
    return [extensionBundleIdentifier stringByAppendingString:OCFPServiceNameSuffix];
}

/// Name of the Darwin notification ("bell") for the given app group identifier.
NS_INLINE NSString *OCFPBellName(NSString *appGroupIdentifier)
{
    return [appGroupIdentifier stringByAppendingString:OCFPBellNameSuffix];
}

#pragma mark - Errors

/** Errors crossing the connection use this domain and an OCFPErrorCode.
 *
 * userInfo carries NSLocalizedDescriptionKey and, where the extension needs an
 * NSFileProviderItem to build its NSFileProviderError (collision, rejected
 * deletion), OCFPErrorItemKey with an item dictionary. A NoSuchItem error names
 * the item that does not exist under OCFPErrorMissingIdentifierKey.
 */
static NSErrorDomain const OCFPErrorDomain = @"OCFPErrorDomain";

/// userInfo key: an item dictionary (see the item keys below).
static NSString *const OCFPErrorItemKey = @"OCFPErrorItemKey";

/** userInfo key of OCFPErrorCodeNoSuchItem: NSString, the identifier of the item that does not exist.
 *
 * The system deletes the item it names, so it matters which one: e.g. the new parent of a
 * move, not the item moved. Without it the extension names the parent for createItem, the
 * new parent for a modifyItem changing the parent, and the item of the request otherwise.
 */
static NSString *const OCFPErrorMissingIdentifierKey = @"OCFPErrorMissingIdentifierKey";

/// Error codes of OCFPErrorDomain. Mirrored by OCC::FileProvider::ErrorCode (where 0 means no error).
typedef NS_ENUM(NSInteger, OCFPErrorCode) {
    OCFPErrorCodeNoSuchItem = 1,
    OCFPErrorCodeServerUnreachable = 2,
    OCFPErrorCodeNotAuthenticated = 3,
    OCFPErrorCodeSyncAnchorExpired = 4,
    OCFPErrorCodePageExpired = 5,
    OCFPErrorCodeFilenameCollision = 6,
    OCFPErrorCodeInsufficientQuota = 7,
    OCFPErrorCodeCannotSynchronize = 8,
    OCFPErrorCodeExcludedFromSync = 9,
    OCFPErrorCodeDeletionRejected = 10,
    OCFPErrorCodeVersionConflict = 11,
    OCFPErrorCodeNotPermitted = 12,
    OCFPErrorCodeUnsupported = 13,
    OCFPErrorCodeCancelled = 14,
    OCFPErrorCodeDirectoryNotEmpty = 15,
};

#pragma mark - Item values

/** Item capabilities (OCFPItemCapabilitiesKey). Mirrored by OCC::FileProvider::Capability.
 *
 * Identical to the SDK raw values (NSFileProviderItemCapabilities); verified by
 * static_assert in xpcbackendadapter_mac.mm. As in the SDK, AddingSubItems aliases
 * Writing and ContentEnumerating aliases Reading. Trashing and ExcludingFromSync
 * are declared but never set.
 */
typedef NS_OPTIONS(NSUInteger, OCFPCapability) {
    OCFPCapabilityAllowsReading = 1 << 0,
    OCFPCapabilityAllowsWriting = 1 << 1,
    OCFPCapabilityAllowsReparenting = 1 << 2,
    OCFPCapabilityAllowsRenaming = 1 << 3,
    OCFPCapabilityAllowsTrashing = 1 << 4,
    OCFPCapabilityAllowsDeleting = 1 << 5,
    OCFPCapabilityAllowsEvicting = 1 << 6,
    OCFPCapabilityAllowsExcludingFromSync = 1 << 7,
    OCFPCapabilityAllowsAddingSubItems = OCFPCapabilityAllowsWriting,
    OCFPCapabilityAllowsContentEnumerating = OCFPCapabilityAllowsReading,
};

/** Content policy (OCFPItemContentPolicyKey). Mirrored by OCC::FileProvider::ContentPolicy.
 *
 * Identical to the SDK raw values (NSFileProviderContentPolicy: Inherited,
 * DownloadLazily, DownloadLazilyAndEvictOnRemoteUpdate, DownloadEagerlyAndKeepDownloaded);
 * verified by static_assert in xpcbackendadapter_mac.mm.
 */
typedef NS_ENUM(NSInteger, OCFPContentPolicy) {
    OCFPContentPolicyInherited = 0,
    OCFPContentPolicyLazy = 1,
    OCFPContentPolicyLazyEvictOnRemoteUpdate = 2,
    OCFPContentPolicyEagerKeep = 3,
};

#pragma mark - Item dictionary keys

/* An item crosses the connection as an NSDictionary with property-list values. */

/// NSString: the item identifier (oc:id, or one of the container identifiers below).
static NSString *const OCFPItemIdKey = @"id";
/// NSString: the parent's identifier.
static NSString *const OCFPItemParentIdKey = @"parentId";
/// NSString: the file name.
static NSString *const OCFPItemFilenameKey = @"filename";
/// NSNumber (BOOL): whether the item is a directory.
static NSString *const OCFPItemIsDirKey = @"isDir";
/// NSNumber (int64): size in bytes.
static NSString *const OCFPItemSizeKey = @"size";
/// NSNumber (int64): modification time, seconds since the epoch.
static NSString *const OCFPItemMtimeKey = @"mtime";
/// NSData: the content version.
static NSString *const OCFPItemContentVersionKey = @"contentVersion";
/// NSData: the metadata version.
static NSString *const OCFPItemMetadataVersionKey = @"metadataVersion";
/// NSNumber (OCFPCapability).
static NSString *const OCFPItemCapabilitiesKey = @"capabilities";
/// NSNumber (BOOL): shared with or by others.
static NSString *const OCFPItemSharedKey = @"shared";
/// NSNumber (OCFPContentPolicy).
static NSString *const OCFPItemContentPolicyKey = @"contentPolicy";
/// NSNumber (BOOL): pinned ("always keep downloaded").
static NSString *const OCFPItemPinnedKey = @"pinned";

/* The baseVersion dictionary of modify and delete. */

/// NSData: the content version the change is based on.
static NSString *const OCFPBaseVersionContentVersionKey = @"contentVersion";
/// NSData: the metadata version the change is based on.
static NSString *const OCFPBaseVersionMetadataVersionKey = @"metadataVersion";

#pragma mark - Actions

/* The Finder actions (performActionWithIdentifier:onItemsWithIdentifiers:). The identifiers are fixed strings, the same
 * in every branded build. Info.plist (NSExtensionFileProviderActions) can't include this header: it spells them out, and
 * PinningTests checks it against these. The C strings are mirrored by OCC::FileProvider::ActionId (fptypes.h),
 * static_asserted in xpcbackendadapter_mac.mm. */

/// "Always Keep Downloaded": the items' content policy becomes "download eagerly and keep downloaded".
#define OCFP_ACTION_PIN_IDENTIFIER "com.owncloud.fileprovider.action.pin"
/// Its inverse: the items are downloaded on demand again.
#define OCFP_ACTION_UNPIN_IDENTIFIER "com.owncloud.fileprovider.action.unpin"

static NSString *const OCFPActionPinIdentifier = @OCFP_ACTION_PIN_IDENTIFIER;
static NSString *const OCFPActionUnpinIdentifier = @OCFP_ACTION_UNPIN_IDENTIFIER;

#pragma mark - Container identifiers

/// Raw value of NSFileProviderRootContainerItemIdentifier.
static NSString *const OCFPRootContainerId = @"NSFileProviderRootContainerItemIdentifier";
/// Raw value of NSFileProviderWorkingSetContainerItemIdentifier.
static NSString *const OCFPWorkingSetContainerId = @"NSFileProviderWorkingSetContainerItemIdentifier";

NS_ASSUME_NONNULL_END
