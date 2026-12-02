// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import os

/// The Finder actions of Info.plist (NSExtensionFileProviderActions): "Always Keep Downloaded" and
/// its inverse.
///
/// Each is offered by its activation rule on the selected items' userInfo (Item.pinnedUserInfoKey):
/// pin when one of them is not pinned, unpin when one of them is. The identifiers cross to the app
/// unchanged (performActionWithIdentifier:onItemsWithIdentifiers:), so they are fixed strings, the
/// same in every branded build; the app's backend (the probe's pin and unpin commands too) knows them.
enum CustomAction {
    /// "Always Keep Downloaded".
    static let pin = NSFileProviderExtensionActionIdentifier("com.owncloud.fileprovider.action.pin")
    /// Its inverse: the items are downloaded on demand again.
    static let unpin = NSFileProviderExtensionActionIdentifier("com.owncloud.fileprovider.action.unpin")

    static let all = [pin, unpin]

    /// The action's name in Finder (NSExtensionFileProviderActionName).
    static func name(of action: NSFileProviderExtensionActionIdentifier) -> String {
        switch action {
        case pin:
            return "Always Keep Downloaded"
        case unpin:
            return "Don't Keep Downloaded"
        default:
            return action.rawValue
        }
    }

    /// The error the system shows for a failed action.
    ///
    /// An app that cannot perform the action yet (Unsupported) gives featureUnsupported with a message
    /// naming the action, instead of whatever technical text the app sent (kept as the underlying error);
    /// everything else as ErrorMapping maps it.
    static func error(_ error: Error, action: NSFileProviderExtensionActionIdentifier) -> Error {
        let mapped = ErrorMapping.fileProviderError(error) as NSError
        guard mapped.domain == NSCocoaErrorDomain, mapped.code == CocoaError.featureUnsupported.rawValue else {
            return mapped
        }
        var userInfo = mapped.userInfo
        userInfo[NSLocalizedDescriptionKey] = "\u{201C}\(name(of: action))\u{201D} is not supported by this version of the app."
        return NSError(domain: mapped.domain, code: mapped.code, userInfo: userInfo)
    }
}

/// Calls a completion handler once; later calls are dropped.
private final class OnceCompletion: @unchecked Sendable {
    private let lock = NSLock()
    private var handler: ((Error?) -> Void)?

    init(_ handler: @escaping (Error?) -> Void) {
        self.handler = handler
    }

    func complete(_ error: Error?) {
        let handler: ((Error?) -> Void)? = lock.withLock {
            defer { self.handler = nil }
            return self.handler
        }
        handler?(error)
    }
}

extension FileProviderExtension: NSFileProviderCustomAction {
    /// Forwards one of CustomAction's actions to the app; any other identifier fails with
    /// featureUnsupported without asking it. Cancelling the progress completes with userCancelled at
    /// once (an action already sent still runs in the app).
    func performAction(identifier actionIdentifier: NSFileProviderExtensionActionIdentifier,
                       onItemsWithIdentifiers itemIdentifiers: [NSFileProviderItemIdentifier],
                       completionHandler: @escaping (Error?) -> Void) -> Progress {
        let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "FileProviderExt", category: "actions")
        let progress = Progress(totalUnitCount: 1)
        let completion = OnceCompletion(completionHandler)
        guard CustomAction.all.contains(actionIdentifier) else {
            logger.error("unknown action \(actionIdentifier.rawValue, privacy: .public)")
            completion.complete(CocoaError(.featureUnsupported, userInfo: [NSLocalizedDescriptionKey: "Unknown action \(actionIdentifier.rawValue)"]))
            return progress
        }
        let identifiers = itemIdentifiers.map(\.rawValue)
        let task = Task { [backend] in
            do {
                try await backend.withBackend { (proxy, finish: @escaping (Result<Void, Error>) -> Void) in
                    proxy.performAction(withIdentifier: actionIdentifier.rawValue, onItemsWithIdentifiers: identifiers) { error in
                        finish(error.map { .failure($0) } ?? .success(()))
                    }
                }
                logger.info("\(actionIdentifier.rawValue, privacy: .public) on \(identifiers.count) item(s): done")
                progress.completedUnitCount = 1
                completion.complete(nil)
            } catch {
                logger.error("\(actionIdentifier.rawValue, privacy: .public) on \(identifiers.count) item(s) failed: \(error.localizedDescription, privacy: .public)")
                completion.complete(CustomAction.error(error, action: actionIdentifier))
            }
        }
        progress.cancellationHandler = {
            task.cancel()
            completion.complete(CocoaError(.userCancelled))
        }
        return progress
    }
}
