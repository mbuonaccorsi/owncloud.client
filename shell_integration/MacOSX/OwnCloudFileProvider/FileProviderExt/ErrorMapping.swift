// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider

/// Turns the errors the extension sees into the errors the system expects.
///
/// The app replies in its own domain (OCFPErrorDomain, OCFPErrorCode); the
/// errors that carry an item (collision, rejected deletion) are built here from
/// the item dictionary under OCFPErrorItemKey, because NSFileProviderItem only
/// exists in the extension. Failures of the connection itself become
/// serverUnreachable.
enum ErrorMapping {
    /// The error the system gets for an error from the backend or the connection.
    ///
    /// itemIdentifier names the item that is missing for a noSuchItem without OCFPErrorMissingIdentifierKey
    /// (the system deletes it): the parent for createItem, the new parent for a modifyItem changing the
    /// parent, else the item of the request.
    /// modifyFailsOnConflict: the request is a modifyItem with the failOnConflict option
    /// (NSFileProviderModifyItemOptions), the only case where the SDK expects
    /// localVersionConflictingWithServer; otherwise a version conflict is cannotSynchronize.
    static func fileProviderError(_ error: Error, itemIdentifier: NSFileProviderItemIdentifier? = nil, modifyFailsOnConflict: Bool = false) -> Error {
        let nsError = error as NSError
        switch nsError.domain {
        case OCFPErrorDomain:
            return fileProviderError(code: OCFPErrorCode(rawValue: nsError.code), from: nsError, itemIdentifier: itemIdentifier,
                                     modifyFailsOnConflict: modifyFailsOnConflict)
        case NSFileProviderErrorDomain:
            return nsError
        case NSCocoaErrorDomain where isConnectionFailure(nsError.code):
            return NSFileProviderError(.serverUnreachable, userInfo: [NSUnderlyingErrorKey: nsError])
        case NSCocoaErrorDomain:
            return nsError
        default:
            return NSFileProviderError(.cannotSynchronize, userInfo: [NSUnderlyingErrorKey: nsError])
        }
    }

    /// The error for a code of OCFPErrorDomain, without a message or item; for errors the extension raises itself.
    static func fileProviderError(code: OCFPErrorCode, modifyFailsOnConflict: Bool = false) -> Error {
        fileProviderError(code: code, from: NSError(domain: OCFPErrorDomain, code: code.rawValue), itemIdentifier: nil,
                          modifyFailsOnConflict: modifyFailsOnConflict)
    }

    private static func fileProviderError(code: OCFPErrorCode?, from error: NSError, itemIdentifier: NSFileProviderItemIdentifier?,
                                          modifyFailsOnConflict: Bool) -> Error {
        var userInfo: [String: Any] = [NSUnderlyingErrorKey: error]
        if let message = error.userInfo[NSLocalizedDescriptionKey] {
            userInfo[NSLocalizedDescriptionKey] = message
        }
        let item = (error.userInfo[OCFPErrorItemKey] as? [AnyHashable: Any]).flatMap(Item.init(dictionary:))

        func provider(_ code: NSFileProviderError.Code) -> Error {
            NSError(domain: NSFileProviderErrorDomain, code: code.rawValue, userInfo: userInfo)
        }
        func cocoa(_ code: CocoaError.Code) -> Error {
            NSError(domain: NSCocoaErrorDomain, code: code.rawValue, userInfo: userInfo)
        }
        // the SDK's item-carrying errors, plus the message and the original error
        func withUserInfo(_ sdkError: NSError) -> Error {
            NSError(domain: sdkError.domain, code: sdkError.code, userInfo: sdkError.userInfo.merging(userInfo) { sdkValue, _ in sdkValue })
        }

        switch code {
        case .noSuchItem:
            // the app knows best which item is missing
            let missing = (error.userInfo[OCFPErrorMissingIdentifierKey] as? String).flatMap { $0.isEmpty ? nil : NSFileProviderItemIdentifier($0) }
            if let identifier = missing ?? itemIdentifier {
                return withUserInfo(NSError.fileProviderErrorForNonExistentItem(withIdentifier: identifier))
            }
            return provider(.noSuchItem)
        case .serverUnreachable:
            return provider(.serverUnreachable)
        case .notAuthenticated:
            return provider(.notAuthenticated)
        case .syncAnchorExpired:
            return provider(.syncAnchorExpired)
        case .pageExpired:
            return provider(.pageExpired)
        case .filenameCollision:
            if let item {
                return withUserInfo(NSError.fileProviderErrorForCollision(with: item))
            }
            return provider(.filenameCollision)
        case .insufficientQuota:
            return provider(.insufficientQuota)
        case .cannotSynchronize:
            return provider(.cannotSynchronize)
        case .excludedFromSync:
            return provider(.excludedFromSync)
        case .deletionRejected:
            if let item {
                return withUserInfo(NSError.fileProviderErrorForRejectedDeletion(of: item))
            }
            return provider(.deletionRejected)
        case .versionConflict:
            if modifyFailsOnConflict, #available(macOS 26.0, *) {
                return provider(.localVersionConflictingWithServer)
            }
            return provider(.cannotSynchronize)
        case .notPermitted:
            return cocoa(.fileWriteNoPermission)
        case .unsupported:
            return cocoa(.featureUnsupported)
        case .cancelled:
            return cocoa(.userCancelled)
        case .directoryNotEmpty:
            return provider(.directoryNotEmpty)
        case nil:
            return provider(.cannotSynchronize)
        @unknown default:
            return provider(.cannotSynchronize)
        }
    }

    /// NSXPCConnectionInterrupted, NSXPCConnectionInvalid, NSXPCConnectionReplyInvalid, ...
    private static func isConnectionFailure(_ code: Int) -> Bool {
        (NSXPCConnectionErrorMinimum ... NSXPCConnectionErrorMaximum).contains(code)
    }
}
