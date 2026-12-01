// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import os

/// The service the app dials in on (NSFileProviderManager getServiceWithName:, or
/// the user-visible URL's services): an anonymous listener whose connections
/// are checked, given both interfaces and handed to BackendConnection.
///
/// Also the extension's side of the wire (OCFPExtensionProtocol), exported on
/// every connection.
final class ServiceSource: NSObject, NSFileProviderServiceSource, NSXPCListenerDelegate, OCFPExtensionProtocol {
    let serviceName: NSFileProviderServiceName

    private let configuration: ExtensionConfiguration
    private let backend: BackendConnection
    private let transfers: Transfers
    private let onTerminate: (String) -> Void
    private let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "FileProviderExt", category: "service")

    private let lock = NSLock()
    private var listener: NSXPCListener?

    /// terminate: what terminateWithReason: does after logging (exits the process in production).
    init(configuration: ExtensionConfiguration, backend: BackendConnection, transfers: Transfers, terminate: @escaping (String) -> Void) {
        serviceName = NSFileProviderServiceName(OCFPServiceName(configuration.extensionBundleIdentifier))
        self.configuration = configuration
        self.backend = backend
        self.transfers = transfers
        self.onTerminate = terminate
        super.init()
    }

    // isRestricted is deliberately not implemented (= false): a restricted service is only reachable through
    // NSFileProviderManager, and the app falls back to the user-visible URL's services. The peer check guards it.

    /// The code signing requirement for the app; nil without a team (ad hoc build): no check.
    var peerRequirement: String? {
        guard !configuration.teamIdentifier.isEmpty else {
            return nil
        }
        return "anchor apple generic and identifier \"\(configuration.appBundleIdentifier)\" and certificate leaf[subject.OU] = \"\(configuration.teamIdentifier)\""
    }

    func makeListenerEndpoint() throws -> NSXPCListenerEndpoint {
        lock.withLock {
            if let listener {
                return listener.endpoint
            }
            let listener = NSXPCListener.anonymous()
            listener.delegate = self
            listener.resume()
            self.listener = listener
            return listener.endpoint
        }
    }

    /// Stops accepting connections; established ones are BackendConnection's.
    func invalidate() {
        let listener: NSXPCListener? = lock.withLock {
            defer { self.listener = nil }
            return self.listener
        }
        listener?.invalidate()
    }

    // MARK: NSXPCListenerDelegate

    func listener(_ listener: NSXPCListener, shouldAcceptNewConnection connection: NSXPCConnection) -> Bool {
        if let requirement = peerRequirement {
            connection.setCodeSigningRequirement(requirement)
        } else {
            logger.warning("the app's code signature is not checked: no team identifier (ad hoc build)")
        }
        connection.exportedInterface = OCFPExtensionInterface()
        connection.exportedObject = self
        connection.remoteObjectInterface = OCFPBackendInterface()

        let link = BackendLink(channel: connection)
        let lost: (String) -> Void = { [backend, logger] how in
            logger.info("the connection from the app was \(how, privacy: .public)")
            // before the actor hears of it: a link lost before attach() is never used
            link.fail(BackendConnection.unreachable("the connection was \(how)"))
            Task {
                await backend.detach(link)
            }
        }
        connection.interruptionHandler = {
            lost("interrupted")
        }
        connection.invalidationHandler = {
            lost("invalidated")
        }
        connection.resume()
        logger.info("accepted a connection from the app (pid \(connection.processIdentifier, privacy: .public))")
        Task { [backend] in
            await backend.attach(link)
        }
        return true
    }

    // MARK: OCFPExtensionProtocol

    func transferProgress(forTransferId transferId: String, completed: Int64, total: Int64) {
        transfers.updateProgress(transferId: transferId, completed: completed, total: total)
    }

    func terminate(withReason reason: String) {
        logger.notice("the app asked the extension to exit: \(reason, privacy: .public)")
        onTerminate(reason)
    }

    func ping(reply: @escaping () -> Void) {
        reply()
    }
}

extension FileProviderExtension: NSFileProviderServicing {
    /// The same source for every item: the app asks on the root container, or on the user-visible root URL.
    func supportedServiceSources(for itemIdentifier: NSFileProviderItemIdentifier,
                                 completionHandler: @escaping ([NSFileProviderServiceSource]?, Error?) -> Void) -> Progress {
        completionHandler([serviceSource], nil)
        let progress = Progress(totalUnitCount: 1)
        progress.completedUnitCount = 1
        return progress
    }
}
