// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import os

/// The extension's end of a connection the app dialled in on (an NSXPCConnection in production).
protocol BackendChannel: AnyObject {
    /// A proxy of the app's backend; a call that cannot be delivered or answered ends in errorHandler instead of its reply.
    func backendProxy(errorHandler: @escaping (Error) -> Void) -> OCFPBackendProtocol?
    func invalidate()
}

extension NSXPCConnection: BackendChannel {
    func backendProxy(errorHandler: @escaping (Error) -> Void) -> OCFPBackendProtocol? {
        remoteObjectProxyWithErrorHandler(errorHandler) as? OCFPBackendProtocol
    }
}

/// One connection from the app and the calls in flight on it.
///
/// Thread-safe: the connection's invalidation and interruption handlers call
/// fail() on an XPC queue, before BackendConnection hears about it, so that a
/// link lost before it was attached is never used.
final class BackendLink: @unchecked Sendable {
    let channel: BackendChannel

    private let lock = NSLock()
    private var pending: [UInt64: (Error) -> Void] = [:]
    private var nextCallId: UInt64 = 0
    private var failed = false

    init(channel: BackendChannel) {
        self.channel = channel
    }

    var isFailed: Bool {
        lock.withLock { failed }
    }

    /// Fails every call in flight with error, and every later one. Idempotent.
    func fail(_ error: Error) {
        let calls: [(Error) -> Void] = lock.withLock {
            failed = true
            defer { pending.removeAll() }
            return Array(pending.values)
        }
        calls.forEach { $0(error) }
    }

    /// Registers the failure path of a call; nil when the link has already failed.
    fileprivate func register(_ failure: @escaping (Error) -> Void) -> UInt64? {
        lock.withLock {
            guard !failed else {
                return nil
            }
            nextCallId += 1
            pending[nextCallId] = failure
            return nextCallId
        }
    }

    fileprivate func unregister(_ callId: UInt64) {
        lock.withLock {
            _ = pending.removeValue(forKey: callId)
        }
    }
}

/// The handlers BackendConnection.onConnected registered; called on no particular thread.
private final class ConnectedHandlers: @unchecked Sendable {
    private let lock = NSLock()
    private var handlers: [@Sendable () -> Void] = []

    func add(_ handler: @escaping @Sendable () -> Void) {
        lock.withLock { handlers.append(handler) }
    }

    func callAll() {
        lock.withLock { handlers }.forEach { $0() }
    }
}

/// Resumes a continuation once; later results are dropped.
private final class OnceContinuation<T>: @unchecked Sendable {
    private let lock = NSLock()
    private var continuation: CheckedContinuation<T, Error>?

    init(_ continuation: CheckedContinuation<T, Error>) {
        self.continuation = continuation
    }

    func resume(with result: Result<T, Error>) {
        let continuation: CheckedContinuation<T, Error>? = lock.withLock {
            defer { self.continuation = nil }
            return self.continuation
        }
        continuation?.resume(with: result)
    }
}

/// The extension's way to the app's backend (OCFPBackendProtocol).
///
/// Only the app can dial: it connects to ServiceSource's listener, which hands
/// each connection to attach(). A new connection is greeted at once (hello) and
/// only replaces the current one when the app's reply arrives: replies are
/// messages, so they pass the peer check, while merely connecting does not.
/// Until then the current connection keeps serving; a new connection lost or
/// failing before its reply is discarded.
///
/// withBackend waits for a greeted connection, ringing the bell (a Darwin
/// notification the app observes) at once and every bellInterval, and fails
/// with serverUnreachable after waitTimeout, or with userCancelled when its task
/// is cancelled. A lost connection fails its calls in flight with serverUnreachable.
///
/// A hello the app refuses (ok = NO) drops the new connection and fails the
/// waiting calls with serverUnreachable. The app's protocol version says what
/// else happens:
/// - newer than the extension's: this binary is stale; the process ends
///   (terminate) so that the system starts the one installed with the app;
/// - older: the app is stale; the extension stays up, requests fail with
///   serverUnreachable at once instead of waiting, and ring the bell at most once
///   per outdatedAppBellInterval (an updated app may dial in; no dial loop with
///   the old one), until a hello succeeds;
/// - the same: refused for another reason (another domain): nothing more.
actor BackendConnection {
    struct Timing {
        var waitTimeout: Duration = .seconds(10)
        var bellInterval: Duration = .seconds(2)
        /// While the app is older than the extension: the least time between two rings.
        var outdatedAppBellInterval: Duration = .seconds(60)
    }

    private let domainIdentifier: String
    private let timing: Timing
    private let ring: @Sendable () -> Void
    private let terminate: @Sendable (String) -> Void
    private let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "FileProviderExt", category: "backend")
    private let connectedHandlers = ConnectedHandlers()

    /// The greeted connection calls go to.
    private var link: BackendLink?
    /// New connections waiting for their hello reply.
    private var candidates: [ObjectIdentifier: BackendLink] = [:]
    private var waiters: [UInt64: (continuation: CheckedContinuation<BackendLink, Error>, timeout: Task<Void, Never>)] = [:]
    private var nextWaiterId: UInt64 = 0
    private var bell: Task<Void, Never>?
    private var invalidated = false
    /// Set when the app refused a hello for its older protocol version, until a hello succeeds.
    private var outdatedApp: String?
    private var lastOutdatedAppRing: ContinuousClock.Instant?

    /// ring posts the bell; see bell(named:). terminate ends the process when the app speaks a newer
    /// protocol version (exit in production).
    init(domainIdentifier: String, timing: Timing = Timing(), ring: @escaping @Sendable () -> Void,
         terminate: @escaping @Sendable (String) -> Void) {
        self.domainIdentifier = domainIdentifier
        self.timing = timing
        self.ring = ring
        self.terminate = terminate
    }

    /// Rings the bell with the given name (OCFPBellName of the App Group).
    static func bell(named name: String) -> @Sendable () -> Void {
        {
            notify_post(name)
        }
    }

    /// The error of every call that could not reach the app.
    static func unreachable(_ reason: String) -> Error {
        NSError(domain: NSFileProviderErrorDomain, code: NSFileProviderError.Code.serverUnreachable.rawValue,
                userInfo: [NSLocalizedDescriptionKey: "The ownCloud app is not reachable: \(reason)"])
    }

    // MARK: Calls

    /// Calls the backend once a greeted connection exists.
    ///
    /// call gets the proxy and a completion to finish with, exactly once. A backend
    /// error ends the call as is (OCFPErrorDomain), a connection failure as
    /// serverUnreachable; map both with ErrorMapping. Cancelling the calling task
    /// ends a wait for the connection with userCancelled (not a call already sent).
    func withBackend<T>(_ call: @escaping (OCFPBackendProtocol, @escaping (Result<T, Error>) -> Void) -> Void) async throws -> T {
        let link = try await connectedLink()
        return try await perform(on: link, call)
    }

    /// Waits for a greeted connection as withBackend does, and returns it: for a series of calls that must all
    /// reach the same connection (withBackend(on:)).
    func greetedLink() async throws -> BackendLink {
        try await connectedLink()
    }

    /// Calls the backend on link only: fails with serverUnreachable, without calling, once link is no longer
    /// the greeted connection (lost, or replaced by a newer one).
    func withBackend<T>(on link: BackendLink, _ call: @escaping (OCFPBackendProtocol, @escaping (Result<T, Error>) -> Void) -> Void) async throws -> T {
        guard self.link === link, !link.isFailed else {
            throw Self.unreachable("the connection changed")
        }
        return try await perform(on: link, call)
    }

    /// handler runs after every hello the app accepted, i.e. for every new greeted connection, on no
    /// particular thread. Registered handlers stay for the connection's lifetime.
    nonisolated func onConnected(_ handler: @escaping @Sendable () -> Void) {
        connectedHandlers.add(handler)
    }

    /// Calls the backend only if a greeted connection exists now; for messages without a reply (cancelTransfer).
    func sendIfConnected(_ message: (OCFPBackendProtocol) -> Void) {
        guard let link, !link.isFailed,
              let proxy = link.channel.backendProxy(errorHandler: { [logger] error in
                  logger.error("message to the app failed: \(error.localizedDescription, privacy: .public)")
              })
        else {
            return
        }
        message(proxy)
    }

    private func perform<T>(on link: BackendLink, _ call: @escaping (OCFPBackendProtocol, @escaping (Result<T, Error>) -> Void) -> Void) async throws -> T {
        try await withCheckedThrowingContinuation { continuation in
            let once = OnceContinuation(continuation)
            guard let callId = link.register({ once.resume(with: .failure($0)) }) else {
                once.resume(with: .failure(Self.unreachable("the connection was lost")))
                return
            }
            let finish: (Result<T, Error>) -> Void = { result in
                link.unregister(callId)
                once.resume(with: result)
            }
            guard let proxy = link.channel.backendProxy(errorHandler: { error in
                finish(.failure(ErrorMapping.fileProviderError(error)))
            }) else {
                finish(.failure(Self.unreachable("no backend proxy")))
                return
            }
            call(proxy, finish)
        }
    }

    // MARK: Waiting for a connection

    private func connectedLink() async throws -> BackendLink {
        if invalidated {
            throw Self.unreachable("the extension was invalidated")
        }
        if let link {
            // lost, but its detach() has not arrived yet: as good as none
            guard link.isFailed else {
                return link
            }
            drop(link)
        }
        if let outdatedApp {
            ringForAnUpdatedApp()
            throw Self.unreachable(outdatedApp)
        }
        nextWaiterId += 1
        let waiterId = nextWaiterId
        return try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { continuation in
                guard !Task.isCancelled else {
                    continuation.resume(throwing: ErrorMapping.fileProviderError(code: .cancelled))
                    return
                }
                let timeout = Task { [timing] in
                    try? await Task.sleep(for: timing.waitTimeout)
                    if !Task.isCancelled {
                        self.endWait(waiterId, throwing: Self.unreachable("no connection within \(timing.waitTimeout)"))
                    }
                }
                waiters[waiterId] = (continuation, timeout)
                startRinging()
            }
        } onCancel: {
            Task {
                await self.endWait(waiterId, throwing: ErrorMapping.fileProviderError(code: .cancelled))
            }
        }
    }

    /// Ends one wait with error, if it is still waiting.
    private func endWait(_ waiterId: UInt64, throwing error: Error) {
        guard let waiter = waiters.removeValue(forKey: waiterId) else {
            return
        }
        logger.info("a request stopped waiting for the app: \(error.localizedDescription, privacy: .public)")
        waiter.timeout.cancel()
        stopRingingIfIdle()
        waiter.continuation.resume(throwing: error)
    }

    /// Ends every wait, with the link or with error.
    private func endAllWaits(_ result: Result<BackendLink, Error>) {
        let ended = waiters.values
        waiters.removeAll()
        stopRingingIfIdle()
        for waiter in ended {
            waiter.timeout.cancel()
            waiter.continuation.resume(with: result)
        }
    }

    private func startRinging() {
        guard bell == nil else {
            return
        }
        bell = Task { [timing, ring, logger] in
            while !Task.isCancelled {
                logger.debug("ringing the bell")
                ring()
                try? await Task.sleep(for: timing.bellInterval)
            }
        }
    }

    /// While the app is outdated: one ring per outdatedAppBellInterval at most.
    private func ringForAnUpdatedApp() {
        let now = ContinuousClock.now
        if let last = lastOutdatedAppRing, now - last < timing.outdatedAppBellInterval {
            return
        }
        lastOutdatedAppRing = now
        logger.debug("ringing the bell for an updated app")
        ring()
    }

    private func stopRingingIfIdle() {
        if waiters.isEmpty {
            bell?.cancel()
            bell = nil
        }
    }

    // MARK: Connections

    /// A connection from the app: greeted now, used once the app replies.
    func attach(_ newLink: BackendLink) {
        if invalidated || newLink.isFailed {
            newLink.channel.invalidate()
            return
        }
        candidates[ObjectIdentifier(newLink)] = newLink
        Task {
            await self.greet(newLink)
        }
    }

    private enum HelloOutcome {
        case accepted(appVersion: String?)
        /// The app replied ok = NO with the same protocol version (another domain).
        case refused(String)
        /// The app replied ok = NO with a newer protocol version.
        case appNewer(String)
        /// The app replied ok = NO with an older protocol version.
        case appOlder(String)
        /// No reply: the connection failed, or the peer's reply did not pass the check.
        case lost(Error)
    }

    private func greet(_ candidate: BackendLink) async {
        let outcome: HelloOutcome
        do {
            outcome = try await perform(on: candidate) { [domainIdentifier] proxy, finish in
                proxy.hello(withProtocolVersion: Int(OCFP_PROTOCOL_VERSION), domainIdentifier: domainIdentifier) { ok, appProtocolVersion, appVersion, error in
                    let mine = Int(OCFP_PROTOCOL_VERSION)
                    let versions = "the app (\(appVersion ?? "unknown version")) speaks protocol version \(appProtocolVersion), this extension \(mine)"
                    if ok && error == nil {
                        finish(.success(.accepted(appVersion: appVersion)))
                    } else if appProtocolVersion > mine {
                        finish(.success(.appNewer(versions)))
                    } else if appProtocolVersion < mine {
                        finish(.success(.appOlder(versions)))
                    } else {
                        finish(.success(.refused(error?.localizedDescription ?? "the app refused the connection")))
                    }
                }
            }
        } catch {
            outcome = .lost(error)
        }
        candidates.removeValue(forKey: ObjectIdentifier(candidate))

        switch outcome {
        case .accepted(let appVersion):
            if invalidated || candidate.isFailed {
                drop(candidate)
                return
            }
            if let link {
                logger.info("a new connection from the app replaces the current one")
                drop(link)
            }
            link = candidate
            outdatedApp = nil
            lastOutdatedAppRing = nil
            logger.info("connected to the app, version \(appVersion ?? "unknown", privacy: .public); \(self.waiters.count) request(s) were waiting")
            endAllWaits(.success(candidate))
            connectedHandlers.callAll()
        case .refused(let reason):
            logger.error("the app refused the connection: \(reason, privacy: .public)")
            drop(candidate)
            // the current connection, if any, keeps serving; nobody waits while there is one
            endAllWaits(.failure(Self.unreachable(reason)))
        case .appNewer(let reason):
            logger.error("the app refused the connection: \(reason, privacy: .public)")
            drop(candidate)
            endAllWaits(.failure(Self.unreachable(reason)))
            // this binary is stale: the system starts the extension again, from the app's bundle, on the next request
            logger.notice("exiting so that the system starts the extension that matches the app")
            terminate(reason)
        case .appOlder(let reason):
            logger.error("the app refused the connection: \(reason, privacy: .public); waiting for an updated app")
            drop(candidate)
            outdatedApp = "the app is older than this extension: \(reason)"
            endAllWaits(.failure(Self.unreachable(reason)))
        case .lost(let error):
            // silently: whoever connected never answered as the app
            logger.info("a new connection was lost before the app greeted it: \(error.localizedDescription, privacy: .public)")
            drop(candidate)
        }
    }

    /// The connection was invalidated or interrupted.
    func detach(_ lostLink: BackendLink) {
        if link === lostLink {
            logger.info("the connection to the app was lost")
        }
        drop(lostLink)
    }

    /// The extension is going away: fails everything and refuses new calls.
    func invalidate() {
        invalidated = true
        endAllWaits(.failure(Self.unreachable("the extension was invalidated")))
        for candidate in Array(candidates.values) {
            drop(candidate)
        }
        if let link {
            drop(link)
        }
    }

    private func drop(_ lostLink: BackendLink) {
        if link === lostLink {
            link = nil
        }
        candidates.removeValue(forKey: ObjectIdentifier(lostLink))
        lostLink.fail(Self.unreachable("the connection was lost"))
        lostLink.channel.invalidate()
    }

    // MARK: For tests

    /// A greeted connection serves calls.
    var isConnected: Bool {
        link.map { !$0.isFailed } ?? false
    }
}
