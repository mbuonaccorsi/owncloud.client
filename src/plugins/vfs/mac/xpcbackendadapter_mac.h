// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

/*
 * The app's end of the XPC connection to the File Provider extension.
 * Objective-C++ only: include from .mm files.
 *
 * Together with fileproviderhost_mac.mm this is the only XPC code in the plugin. The NSXPCInterfaces
 * of both sides come from OCFPBackendInterface() and OCFPExtensionInterface() (OCFileProviderInterfaces.h).
 */

#pragma once

#import <Foundation/Foundation.h>

#import "OCFileProviderProtocol.h"

#include "backendservice.h"
#include "fptypes.h"

#include <optional>

NS_ASSUME_NONNULL_BEGIN

namespace OCC::FileProvider::Xpc {

/// The wire dictionary of an item (OCFPItem*Key keys).
NSDictionary *toDictionary(const Item &item);

/** The item of a wire dictionary.
 *
 * The extension is untrusted: a missing key or a value of the wrong type
 * leaves the field at its default. nullopt when dict is not a dictionary.
 */
std::optional<Item> itemFromDictionary(id _Nullable dict);

/// The version of a baseVersion dictionary (OCFPBaseVersion*Key keys); empty versions when not a dictionary.
ItemVersion versionFromDictionary(id _Nullable dict);

/** NSError(OCFPErrorDomain, code, userInfo); nil when error is None.
 *
 * userInfo: NSLocalizedDescriptionKey, OCFPErrorItemKey when error.item is set, OCFPErrorMissingIdentifierKey
 * when error.missingId is not empty.
 */
NSError *_Nullable toNSError(const Error &error);

} // namespace OCC::FileProvider::Xpc

/** Exported on the connection to the extension; serves OCFPBackendProtocol from a BackendService.
 *
 * Calls arrive on XPC queues. Each is converted, posted to the Qt main thread
 * with postToMainThread() (fileproviderhost_mac.h), handed to the backend there, and its
 * result converted back. A createItem completing without error with an Item whose id is
 * empty ("not matched") is answered with a nil item and a nil error. File handles are dup()ed on arrival; the backend owns
 * the duplicate, the extension keeps its own descriptor.
 *
 * Every reply block is invoked exactly once: with the backend's result, or with
 * OCFPErrorCodeServerUnreachable when no backend is set, or when a call or its
 * completion is dropped unanswered (also at shutdown).
 */
@interface OCFPBackendAdapter : NSObject <OCFPBackendProtocol>

/// Main thread only. backend may be null; it is not owned.
- (instancetype)initWithBackend:(OCC::FileProvider::BackendService *_Nullable)backend NS_DESIGNATED_INITIALIZER;
- (instancetype)init NS_UNAVAILABLE;

/// Main thread only. Calls not yet handed over go to the new backend; null answers them ServerUnreachable.
- (void)setBackend:(OCC::FileProvider::BackendService *_Nullable)backend;

@end

NS_ASSUME_NONNULL_END
