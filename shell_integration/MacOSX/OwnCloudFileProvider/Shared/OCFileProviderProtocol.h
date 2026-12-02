// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

/*
 * The wire contract between the File Provider extension and the client app,
 * spoken over one bidirectional NSXPCConnection per domain. Single source of
 * truth for both sides: the extension imports it through its bridging header,
 * the client's mac VFS plugin from Objective-C++.
 *
 * Plain Objective-C on Foundation only: no Qt, no FileProvider import.
 *
 * Conventions:
 * - Items are NSDictionary with property-list values and the keys of
 *   OCFileProviderKeys.h. Pages and sync anchors are opaque NSData from the app.
 * - Errors are NSError in OCFPErrorDomain (see OCFileProviderKeys.h); the
 *   extension converts them to NSFileProviderError.
 * - Every reply block is called exactly once. On error, the other reply
 *   arguments are nil / 0 / NO.
 * - NSFileProviderItemFields and the create/modify/delete options cross as
 *   their raw NSUInteger values.
 * - File contents never cross as bytes or paths: the extension passes an
 *   NSFileHandle it opened, and keeps ownership of it. The app works on a
 *   dup() of its descriptor.
 */

#pragma once

#import <Foundation/Foundation.h>

#import "OCFileProviderKeys.h"

NS_ASSUME_NONNULL_BEGIN

/// Exported by the app, called by the extension.
@protocol OCFPBackendProtocol

/// Handshake, the first call on a connection. ok is NO when the app refuses the connection: another
/// protocol version, or another domain (with error). appProtocolVersion is always the app's
/// OCFP_PROTOCOL_VERSION, so the extension can tell which side is out of date.
- (void)helloWithProtocolVersion:(NSInteger)protocolVersion
                domainIdentifier:(NSString *)domainIdentifier
                           reply:(void (^)(BOOL ok, NSInteger appProtocolVersion, NSString *_Nullable appVersion, NSError *_Nullable error))reply;

/// The item for an identifier.
- (void)itemForIdentifier:(NSString *)identifier
                    reply:(void (^)(NSDictionary *_Nullable item, NSError *_Nullable error))reply;

/// One page of a container's children (or of the working set).
/// page is nil for the first page; nextPage is nil after the last one.
- (void)enumerateItemsInContainer:(NSString *)containerIdentifier
                             page:(NSData *_Nullable)page
                            reply:(void (^)(NSArray<NSDictionary *> *_Nullable items, NSData *_Nullable nextPage, NSError *_Nullable error))reply;

/// The current sync anchor of a container.
- (void)currentSyncAnchorForContainer:(NSString *)containerIdentifier
                                reply:(void (^)(NSData *_Nullable anchor, NSError *_Nullable error))reply;

/// Changes since an anchor, at most limit of them. moreComing: call again with newAnchor.
- (void)enumerateChangesInContainer:(NSString *)containerIdentifier
                         fromAnchor:(NSData *)anchor
                              limit:(NSInteger)limit
                              reply:(void (^)(NSArray<NSDictionary *> *_Nullable updatedItems,
                                        NSArray<NSString *> *_Nullable deletedIdentifiers,
                                        NSData *_Nullable newAnchor,
                                        BOOL moreComing,
                                        NSError *_Nullable error))reply;

/// Download an item's contents into destination (opened for writing by the extension).
/// requestedVersion is the content version wanted, nil for the current one.
/// The reply's item describes the version written.
- (void)fetchContentsForIdentifier:(NSString *)identifier
                  requestedVersion:(NSData *_Nullable)requestedVersion
                       destination:(NSFileHandle *)destination
                        transferId:(NSString *)transferId
                             reply:(void (^)(NSDictionary *_Nullable item, NSError *_Nullable error))reply;

/// Create an item from a template. contents is nil for directories, or when fields lacks Contents.
/// nil item + nil error = not matched; valid only for mayAlreadyExist (NSFileProviderCreateItemOptions) for a file the system
/// found without contents (no URL).
- (void)createItemFromTemplate:(NSDictionary *)itemTemplate
                        fields:(NSUInteger)fields
                      contents:(NSFileHandle *_Nullable)contents
                       options:(NSUInteger)options
                    transferId:(NSString *)transferId
                         reply:(void (^)(NSDictionary *_Nullable item, NSUInteger remainingFields, BOOL shouldFetchContent, NSError *_Nullable error))reply;

/// Apply local changes (changedFields) to an item. baseVersion holds the OCFPBaseVersion keys.
- (void)modifyItem:(NSDictionary *)item
       baseVersion:(NSDictionary *)baseVersion
     changedFields:(NSUInteger)changedFields
          contents:(NSFileHandle *_Nullable)contents
           options:(NSUInteger)options
        transferId:(NSString *)transferId
             reply:(void (^)(NSDictionary *_Nullable item, NSUInteger remainingFields, BOOL shouldFetchContent, NSError *_Nullable error))reply;

/// Delete an item. baseVersion holds the OCFPBaseVersion keys.
- (void)deleteItemWithIdentifier:(NSString *)identifier
                     baseVersion:(NSDictionary *)baseVersion
                         options:(NSUInteger)options
                           reply:(void (^)(NSError *_Nullable error))reply;

/// Cancel a running transfer. Its pending call still replies (with OCFPErrorCodeCancelled).
- (void)cancelTransfer:(NSString *)transferId;

/// The set of materialised items, sent in batches; the last batch completes the set.
- (void)materializedItemsChanged:(NSArray<NSString *> *)identifiers
                     isLastBatch:(BOOL)isLastBatch
                           reply:(void (^)(void))reply;

/// A custom action (NSExtensionFileProviderActions) on some items.
- (void)performActionWithIdentifier:(NSString *)actionIdentifier
             onItemsWithIdentifiers:(NSArray<NSString *> *)itemIdentifiers
                              reply:(void (^)(NSError *_Nullable error))reply;

@end

/// Exported by the extension, called by the app.
@protocol OCFPExtensionProtocol

/// Progress of a transfer started by fetchContents / createItem / modifyItem.
- (void)transferProgressForTransferId:(NSString *)transferId
                            completed:(int64_t)completed
                                total:(int64_t)total;

/// The extension should exit, e.g. after a protocol version mismatch, so the system starts the current binary.
- (void)terminateWithReason:(NSString *)reason;

/// Liveness check.
- (void)pingWithReply:(void (^)(void))reply;

@end

NS_ASSUME_NONNULL_END
