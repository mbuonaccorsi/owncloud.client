// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import os

/// What the extension learns from its own bundle.
struct ExtensionConfiguration {
    /// The extension's bundle identifier; names the service (OCFPServiceName).
    var extensionBundleIdentifier: String
    /// The client app's code signing identifier (Info.plist OCFPAppBundleIdentifier).
    var appBundleIdentifier: String
    /// The team signing the app; empty for ad hoc builds: no peer check (Info.plist OCFPTeamIdentifier).
    var teamIdentifier: String
    /// The App Group shared with the app; names the bell (NSExtensionFileProviderDocumentGroup).
    var documentGroup: String

    init(extensionBundleIdentifier: String, appBundleIdentifier: String, teamIdentifier: String, documentGroup: String) {
        self.extensionBundleIdentifier = extensionBundleIdentifier
        self.appBundleIdentifier = appBundleIdentifier
        self.teamIdentifier = teamIdentifier
        self.documentGroup = documentGroup
    }

    init(bundle: Bundle) {
        let extensionAttributes = bundle.object(forInfoDictionaryKey: "NSExtension") as? [String: Any]
        self.init(extensionBundleIdentifier: bundle.bundleIdentifier ?? "",
                  appBundleIdentifier: Self.setting(bundle.object(forInfoDictionaryKey: "OCFPAppBundleIdentifier")),
                  teamIdentifier: Self.setting(bundle.object(forInfoDictionaryKey: "OCFPTeamIdentifier")),
                  documentGroup: Self.setting(extensionAttributes?["NSExtensionFileProviderDocumentGroup"]))
    }

    /// A string from Info.plist; empty when missing or an unexpanded build setting.
    private static func setting(_ value: Any?) -> String {
        guard let string = value as? String, !string.hasPrefix("$(") else {
            return ""
        }
        return string
    }
}

/// The extension's principal class (NSExtensionPrincipalClass in Info.plist).
///
/// A forwarder: every request goes to the client app's backend over the
/// connection the app dials in on (ServiceSource, BackendConnection), and the
/// app decides. The one local answer: a modification of only the fields the
/// backend discards anyway succeeds with the item as the app has it.
/// The Finder actions are in CustomActions.swift.
final class FileProviderExtension: NSObject, NSFileProviderReplicatedExtension {
    let domain: NSFileProviderDomain
    let backend: BackendConnection
    let transfers: Transfers
    let serviceSource: ServiceSource
    let materializedItems: MaterializedItems

    private let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "FileProviderExt", category: "extension")

    convenience init(domain: NSFileProviderDomain) {
        let configuration = ExtensionConfiguration(bundle: .main)
        // the system starts the extension again on the next request
        let terminate: @Sendable (String) -> Void = { _ in exit(0) }
        let backend = BackendConnection(domainIdentifier: domain.identifier.rawValue,
                                        ring: BackendConnection.bell(named: OCFPBellName(configuration.documentGroup)),
                                        terminate: terminate)
        self.init(domain: domain, configuration: configuration, backend: backend,
                  temporaryDirectory: {
                      guard let manager = NSFileProviderManager(for: domain) else {
                          throw NSFileProviderError(.providerDomainNotFound)
                      }
                      return try manager.temporaryDirectoryURL()
                  },
                  terminate: terminate,
                  materializedEnumerator: {
                      guard let manager = NSFileProviderManager(for: domain) else {
                          throw NSFileProviderError(.providerDomainNotFound)
                      }
                      return manager.enumeratorForMaterializedItems()
                  })
    }

    /// temporaryDirectory: where downloads go; terminate: what the app's terminateWithReason: does after logging;
    /// materializedEnumerator: the system's enumerator of the materialised items (MaterializedItems).
    init(domain: NSFileProviderDomain, configuration: ExtensionConfiguration, backend: BackendConnection,
         temporaryDirectory: @escaping () throws -> URL, terminate: @escaping (String) -> Void,
         materializedEnumerator: @escaping () throws -> NSFileProviderEnumerator = { throw NSFileProviderError(.providerDomainNotFound) }) {
        self.domain = domain
        self.backend = backend
        transfers = Transfers(backend: backend, temporaryDirectory: temporaryDirectory)
        materializedItems = MaterializedItems(backend: backend, enumerator: materializedEnumerator)
        // a change while the app was away, or a set the app dropped with a lost connection: every new
        // connection gets the whole set
        backend.onConnected { [weak materializedItems] in
            materializedItems?.update {}
        }
        serviceSource = ServiceSource(configuration: configuration, backend: backend, transfers: transfers, terminate: terminate)
        super.init()
        if configuration.teamIdentifier.isEmpty {
            logger.warning("no team identifier: the app's code signature will not be checked")
        }
        logger.info("started for domain \(domain.identifier.rawValue, privacy: .private)")
    }

    func invalidate() {
        logger.info("invalidated")
        serviceSource.invalidate()
        Task { [backend] in
            await backend.invalidate()
        }
    }

    // MARK: Reading

    func item(for identifier: NSFileProviderItemIdentifier,
              request: NSFileProviderRequest,
              completionHandler: @escaping (NSFileProviderItem?, Error?) -> Void) -> Progress {
        Task {
            do {
                completionHandler(try await fetchItem(identifier), nil)
            } catch {
                completionHandler(nil, ErrorMapping.fileProviderError(error, itemIdentifier: identifier))
            }
        }
        return Progress()
    }

    /// The app's current item; errors unmapped.
    private func fetchItem(_ identifier: NSFileProviderItemIdentifier) async throws -> Item {
        let dictionary: [AnyHashable: Any] = try await backend.withBackend { proxy, finish in
            proxy.item(forIdentifier: identifier.rawValue) { item, error in
                if let error {
                    finish(.failure(error))
                } else {
                    finish(.success(item ?? [:]))
                }
            }
        }
        guard let item = Item(dictionary: dictionary) else {
            throw ErrorMapping.fileProviderError(code: .cannotSynchronize)
        }
        return item
    }

    func fetchContents(for itemIdentifier: NSFileProviderItemIdentifier,
                       version requestedVersion: NSFileProviderItemVersion?,
                       request: NSFileProviderRequest,
                       completionHandler: @escaping (URL?, NSFileProviderItem?, Error?) -> Void) -> Progress {
        transfers.download(itemIdentifier, version: requestedVersion, completionHandler: completionHandler)
    }

    func enumerator(for containerItemIdentifier: NSFileProviderItemIdentifier,
                    request: NSFileProviderRequest) throws -> NSFileProviderEnumerator {
        if containerItemIdentifier == .trashContainer {
            return EmptyEnumerator()
        }
        return Enumerator(container: containerItemIdentifier, backend: backend)
    }

    /// The set of downloaded items changed (a download, an eviction): the app gets the whole set.
    func materializedItemsDidChange(completionHandler: @escaping () -> Void) {
        materializedItems.update(completionHandler: completionHandler)
    }

    // MARK: Writing

    /// Fields the backend accepts and discards (backendservice.h): local metadata the server doesn't keep.
    /// The system changes them on read-only items too.
    static let discardedFields: NSFileProviderItemFields = [
        .lastUsedDate, .tagData, .favoriteRank, .creationDate, .fileSystemFlags, .extendedAttributes, .typeAndCreator,
    ]

    func createItem(basedOn itemTemplate: NSFileProviderItem,
                    fields: NSFileProviderItemFields,
                    contents url: URL?,
                    options: NSFileProviderCreateItemOptions = [],
                    request: NSFileProviderRequest,
                    completionHandler: @escaping (NSFileProviderItem?, NSFileProviderItemFields, Bool, Error?) -> Void) -> Progress {
        transfers.create(itemTemplate, fields: fields, contents: url, options: options, completionHandler: completionHandler)
    }

    func modifyItem(_ item: NSFileProviderItem,
                    baseVersion version: NSFileProviderItemVersion,
                    changedFields: NSFileProviderItemFields,
                    contents newContents: URL?,
                    options: NSFileProviderModifyItemOptions = [],
                    request: NSFileProviderRequest,
                    completionHandler: @escaping (NSFileProviderItem?, NSFileProviderItemFields, Bool, Error?) -> Void) -> Progress {
        guard Self.discardedFields.isSuperset(of: changedFields) else {
            return transfers.modify(item, baseVersion: version, changedFields: changedFields, contents: newContents, options: options,
                                    completionHandler: completionHandler)
        }
        // only discarded fields: done, the item stays as the app has it
        let identifier = item.itemIdentifier
        Task {
            do {
                completionHandler(try await fetchItem(identifier), [], false, nil)
            } catch {
                completionHandler(nil, [], false, ErrorMapping.fileProviderError(error, itemIdentifier: identifier))
            }
        }
        return Progress()
    }

    func deleteItem(identifier: NSFileProviderItemIdentifier,
                    baseVersion version: NSFileProviderItemVersion,
                    options: NSFileProviderDeleteItemOptions = [],
                    request: NSFileProviderRequest,
                    completionHandler: @escaping (Error?) -> Void) -> Progress {
        let baseVersion = Item.dictionary(of: version)
        let task = Task {
            do {
                try await backend.withBackend { (proxy, finish: @escaping (Result<Void, Error>) -> Void) in
                    proxy.deleteItem(withIdentifier: identifier.rawValue, baseVersion: baseVersion, options: options.rawValue) { error in
                        finish(error.map { .failure($0) } ?? .success(()))
                    }
                }
                completionHandler(nil)
            } catch let error as NSError where error.domain == OCFPErrorDomain && error.code == OCFPErrorCode.noSuchItem.rawValue {
                // already gone: done (an error would make the system retry forever)
                logger.info("deleted an item the app does not know: \(identifier.rawValue, privacy: .private)")
                completionHandler(nil)
            } catch {
                completionHandler(ErrorMapping.fileProviderError(error, itemIdentifier: identifier))
            }
        }
        // no transfer: cancelling only ends a wait for the app
        let progress = Progress()
        progress.cancellationHandler = {
            task.cancel()
        }
        return progress
    }
}
