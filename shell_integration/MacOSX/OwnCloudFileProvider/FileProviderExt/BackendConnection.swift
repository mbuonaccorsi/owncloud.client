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

    /// The hello of this link; set and read by BackendConnection only.
    fileprivate var handshake: Task<Void, Error>?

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
/// each connection to attach(). withBackend waits for a connection, ringing the
/// bell (a Darwin notification the app observes) at once and every
/// bellInterval, and fails with serverUnreachable after waitTimeout. The first
/// call on every connection is hello; a refused hello drops the connection.
/// A lost connection fails its calls in flight with serverUnreachable.
actor BackendConnection {
    struct Timing {
        var waitTimeout: Duration = .seconds(10)
        var bellInterval: Duration = .seconds(2)
    }

    private let domainIdentifier: String
    private let timing: Timing
    private let ring: @Sendable () -> Void
    private let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "FileProviderExt", category: "backend")

    private var link: BackendLink?
    private var waiters: [UInt64: (continuation: CheckedContinuation<BackendLink, Error>, timeout: Task<Void, Never>)] = [:]
    private var nextWaiterId: UInt64 = 0
    private var bell: Task<Void, Never>?
    private var invalidated = false

    /// ring posts the bell; see bell(named:).
    init(domainIdentifier: String, timing: Timing = Timing(), ring: @escaping @Sendable () -> Void) {
        self.domainIdentifier = domainIdentifier
        self.timing = timing
        self.ring = ring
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

    /// Calls the backend once connected and greeted.
    ///
    /// call gets the proxy and a completion to finish with, exactly once. A backend
    /// error ends the call as is (OCFPErrorDomain), a connection failure as
    /// serverUnreachable; map both with ErrorMapping.
    func withBackend<T>(_ call: @escaping (OCFPBackendProtocol, @escaping (Result<T, Error>) -> Void) -> Void) async throws -> T {
        let link = try await connectedLink()
        try await greet(link)
        return try await perform(on: link, call)
    }

    /// Calls the backend only if a greeted connection exists now; for messages without a reply (cancelTransfer).
    func sendIfConnected(_ message: (OCFPBackendProtocol) -> Void) async {
        guard let link, !link.isFailed, let handshake = link.handshake, (try? await handshake.value) != nil,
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

    // MARK: Connection

    private func connectedLink() async throws -> BackendLink {
        if invalidated {
            throw Self.unreachable("the extension was invalidated")
        }
        if let link {
            return link
        }
        return try await withCheckedThrowingContinuation { continuation in
            nextWaiterId += 1
            let waiterId = nextWaiterId
            let timeout = Task { [timing] in
                try? await Task.sleep(for: timing.waitTimeout)
                if !Task.isCancelled {
                    self.waitTimedOut(waiterId)
                }
            }
            waiters[waiterId] = (continuation, timeout)
            startRinging()
        }
    }

    private func waitTimedOut(_ waiterId: UInt64) {
        guard let waiter = waiters.removeValue(forKey: waiterId) else {
            return
        }
        logger.error("no connection from the app in time")
        stopRingingIfIdle()
        waiter.continuation.resume(throwing: Self.unreachable("no connection within \(timing.waitTimeout)"))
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

    private func stopRingingIfIdle() {
        if waiters.isEmpty {
            bell?.cancel()
            bell = nil
        }
    }

    /// Hello once per link; every caller waits for the same one.
    private func greet(_ link: BackendLink) async throws {
        let handshake: Task<Void, Error>
        if let existing = link.handshake {
            handshake = existing
        } else {
            handshake = Task { try await self.hello(on: link) }
            link.handshake = handshake
        }
        try await handshake.value
    }

    private func hello(on link: BackendLink) async throws {
        let reply: (ok: Bool, appVersion: String?)
        do {
            reply = try await perform(on: link) { [domainIdentifier] proxy, finish in
                proxy.hello(withProtocolVersion: Int(OCFP_PROTOCOL_VERSION), domainIdentifier: domainIdentifier) { ok, appVersion, error in
                    if let error {
                        finish(.failure(error))
                    } else {
                        finish(.success((ok, appVersion)))
                    }
                }
            }
        } catch {
            logger.error("hello failed: \(error.localizedDescription, privacy: .public)")
            drop(link)
            throw Self.unreachable("the app did not accept the connection")
        }
        guard reply.ok else {
            logger.error("the app (\(reply.appVersion ?? "unknown version", privacy: .public)) refused protocol version \(OCFP_PROTOCOL_VERSION)")
            drop(link)
            throw Self.unreachable("the app speaks another protocol version")
        }
        logger.info("connected to the app, version \(reply.appVersion ?? "unknown", privacy: .public)")
    }

    /// A connection from the app; replaces the current one. Resumes everyone waiting for a connection.
    func attach(_ newLink: BackendLink) {
        if invalidated || newLink.isFailed {
            newLink.channel.invalidate()
            return
        }
        if let link {
            logger.info("a new connection from the app replaces the current one")
            drop(link)
        }
        link = newLink
        let resumed = waiters.values
        waiters.removeAll()
        stopRingingIfIdle()
        logger.info("the app connected; \(resumed.count) request(s) were waiting")
        for waiter in resumed {
            waiter.timeout.cancel()
            waiter.continuation.resume(returning: newLink)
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
        let failed = waiters.values
        waiters.removeAll()
        stopRingingIfIdle()
        for waiter in failed {
            waiter.timeout.cancel()
            waiter.continuation.resume(throwing: Self.unreachable("the extension was invalidated"))
        }
        if let link {
            drop(link)
        }
    }

    private func drop(_ lostLink: BackendLink) {
        if link === lostLink {
            link = nil
        }
        lostLink.fail(Self.unreachable("the connection was lost"))
        lostLink.channel.invalidate()
    }

    // MARK: For tests

    var isConnected: Bool {
        link != nil
    }
}
