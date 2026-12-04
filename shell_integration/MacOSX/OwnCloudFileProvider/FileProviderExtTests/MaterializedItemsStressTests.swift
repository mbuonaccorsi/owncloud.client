// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

import FileProvider
import XCTest

/// A small seeded generator (SplitMix64): a failing run is repeated with its seed (FP_STRESS_SEED).
final class SeededRandom: @unchecked Sendable {
    private let lock = NSLock()
    private var state: UInt64

    init(seed: UInt64) {
        state = seed
    }

    /// 0 ..< upper
    func next(_ upper: Int) -> Int {
        lock.withLock {
            state &+= 0x9E37_79B9_7F4A_7C15
            var z = state
            z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
            z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
            return Int((z ^ (z >> 31)) % UInt64(upper))
        }
    }
}

/// The system's set of materialised items, as the test changes it: every change is a new version, and the
/// identifiers carry it ("v3-17"), so that a received batch says which set it is a part of.
final class MaterializedModel: @unchecked Sendable {
    static let pageSize = 700

    private let lock = NSLock()
    private var version = 0
    private var size = 0
    private var _reads = 0
    /// version -> the set as it was read
    private var snapshots: [Int: [String]] = [0: []]

    var currentVersion: Int { lock.withLock { version } }
    /// How many times the extension asked for the set.
    var reads: Int { lock.withLock { _reads } }

    func snapshot(_ version: Int) -> [String]? { lock.withLock { snapshots[version] } }

    func change(toSize newSize: Int) {
        lock.withLock {
            version += 1
            size = newSize
            snapshots[version] = (0 ..< newSize).map { "v\(version)-\($0)" }
        }
    }

    /// What MaterializedItems' enumerator closure returns.
    func enumerator() -> NSFileProviderEnumerator {
        let set: [String] = lock.withLock {
            _reads += 1
            return snapshots[version] ?? []
        }
        return FakeMaterializedEnumerator(pages: stride(from: 0, to: set.count, by: Self.pageSize).map { Array(set[$0 ..< min($0 + Self.pageSize, set.count)]) })
    }

    /// The version an identifier belongs to.
    static func version(of identifier: String) -> Int? {
        guard identifier.hasPrefix("v"), let dash = identifier.firstIndex(of: "-") else {
            return nil
        }
        return Int(identifier[identifier.index(after: identifier.startIndex) ..< dash])
    }
}

/// Every batch any connection got, in the order they arrived.
final class BatchLog: @unchecked Sendable {
    private let lock = NSLock()
    private var _versions: [Int] = []

    /// The set version of each non-empty batch.
    var versions: [Int] { lock.withLock { _versions } }

    func record(_ identifiers: [String]) {
        guard let first = identifiers.first, let version = MaterializedModel.version(of: first) else {
            return
        }
        lock.withLock { _versions.append(version) }
    }
}

/// What came of one request: how often its completion ran, and how many reads had been made then.
final class Requests: @unchecked Sendable {
    private let lock = NSLock()
    private var _completions: [Int] = []
    private var _readsAtIssue: [Int] = []
    private var _readsAtCompletion: [Int?] = []

    var completions: [Int] { lock.withLock { _completions } }
    var readsAtIssue: [Int] { lock.withLock { _readsAtIssue } }
    var readsAtCompletion: [Int?] { lock.withLock { _readsAtCompletion } }
    var allDone: Bool { lock.withLock { !_completions.contains(0) } }

    func issue(_ ext: FileProviderExtension, model: MaterializedModel) {
        let index: Int = lock.withLock {
            _completions.append(0)
            _readsAtIssue.append(model.reads)
            _readsAtCompletion.append(nil)
            return _completions.count - 1
        }
        ext.materializedItemsDidChange { [self] in
            let reads = model.reads
            lock.withLock {
                _completions[index] += 1
                if _readsAtCompletion[index] == nil {
                    _readsAtCompletion[index] = reads
                }
            }
        }
    }
}

final class MaterializedItemsStressTests: XCTestCase {
    private enum Kind: String {
        case accepted, refusedOtherDomain, appNewer, appOlder
    }

    private struct Connection {
        let kind: Kind
        let backend: MockBackend
        let link: BackendLink
        let index: Int
    }

    /// A backend of one kind; its batches are slow now and then.
    private func makeBackend(_ kind: Kind, random: SeededRandom, log: BatchLog, immediateHello: Bool = false) -> MockBackend {
        let backend = MockBackend()
        backend.hello = { _, _, reply in
            let answer: () -> Void = {
                switch kind {
                case .accepted: reply(true, myProtocolVersion, "1.0-test", nil)
                case .refusedOtherDomain: reply(false, myProtocolVersion, nil, MockBackend.error(.unsupported, "another domain"))
                case .appNewer: reply(false, myProtocolVersion + 1, "2.0", nil)
                case .appOlder: reply(false, myProtocolVersion - 1, "0.9", nil)
                }
            }
            let delay = !immediateHello && random.next(4) == 0 ? random.next(8) : 0
            if delay == 0 {
                answer()
            } else {
                DispatchQueue.global().asyncAfter(deadline: .now() + .milliseconds(delay), execute: answer)
            }
        }
        backend.materializedItemsChanged = { identifiers, _, reply in
            log.record(identifiers)
            switch random.next(10) {
            case 0 ..< 6: reply()
            case 6 ..< 9: DispatchQueue.global().asyncAfter(deadline: .now() + .milliseconds(1 + random.next(5)), execute: reply)
            default: DispatchQueue.global().asyncAfter(deadline: .now() + .milliseconds(30), execute: reply)
            }
        }
        return backend
    }

    /// Splits what a connection got into the sets it was sent, and checks each against the set the system had when
    /// that update read it: never a part of one update followed by a part of another, nothing out of order.
    private func checkReceived(_ connection: Connection, model: MaterializedModel, _ context: String) {
        let batches = connection.backend.materializedBatches
        var openVersion: Int?
        var received: [String] = []
        var completeVersions: [Int] = []
        for (position, batch) in batches.enumerated() {
            let where_ = "\(context): connection \(connection.index), batch \(position)"
            if batch.identifiers.isEmpty {
                XCTAssertNil(openVersion, "\(where_): an empty batch inside a set")
                XCTAssertTrue(batch.isLast, "\(where_): an empty batch is the whole (empty) set")
                completeVersions.append(-1)
                continue
            }
            guard let version = MaterializedModel.version(of: batch.identifiers[0]) else {
                XCTFail("\(where_): foreign identifier \(batch.identifiers[0])")
                return
            }
            if let openVersion {
                XCTAssertEqual(version, openVersion, "\(where_): a batch of version \(version) inside a set of version \(openVersion): two updates mixed")
            } else {
                XCTAssertTrue(received.isEmpty)
            }
            XCTAssertTrue(batch.identifiers.allSatisfy { MaterializedModel.version(of: $0) == version }, "\(where_): one batch of two sets")
            XCTAssertLessThanOrEqual(batch.identifiers.count, MaterializedItems.batchSize, where_)
            if !batch.isLast {
                XCTAssertEqual(batch.identifiers.count, MaterializedItems.batchSize, "\(where_): only the last batch is short")
            }
            openVersion = version
            received += batch.identifiers
            if batch.isLast {
                XCTAssertTrue(received == model.snapshot(version), "\(where_): the complete set (\(received.count) items) differs from the system's set of version \(version) (\(model.snapshot(version)?.count ?? -1) items)")
                completeVersions.append(version)
                openVersion = nil
                received = []
            }
        }
        // a set cut short by a lost or replaced connection is the last thing the connection got
        if openVersion != nil {
            XCTAssertNotEqual(connection.kind, .refusedOtherDomain)
        }
        let versions = completeVersions.filter { $0 >= 0 }
        XCTAssertEqual(versions, versions.sorted(), "\(context): connection \(connection.index) got an older set after a newer one: \(versions)")
    }

    private func run(seed: UInt64, steps: Int) async throws {
        let random = SeededRandom(seed: seed)
        let context = "seed \(seed)"
        let model = MaterializedModel()
        let log = BatchLog()
        let requests = Requests()
        let terminations = Terminations()
        let timing = BackendConnection.Timing(waitTimeout: .milliseconds(200), bellInterval: .milliseconds(50), outdatedAppBellInterval: .milliseconds(50))
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: timing, ring: Bell().ring, terminate: terminations.terminate)
        let directory = try makeTemporaryDirectory(self)
        let ext = FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                        configuration: makeConfiguration(), backend: connection, temporaryDirectory: { directory },
                                        terminate: { _ in XCTFail("terminated") }, materializedEnumerator: { model.enumerator() })
        var connections: [Connection] = []
        let sizes = [0, 1, 2, 499, 500, 501, 999, 1000, 1001, 1500, 2000]

        func attach(_ kind: Kind, immediateHello: Bool = false) async {
            let backend = makeBackend(kind, random: random, log: log, immediateHello: immediateHello)
            let link = BackendLink(channel: MockChannel(backend: backend))
            connections.append(Connection(kind: kind, backend: backend, link: link, index: connections.count))
            await connection.attach(link)
        }

        model.change(toSize: sizes[random.next(sizes.count)])
        for _ in 0 ..< steps {
            switch random.next(12) {
            case 0 ... 2:
                requests.issue(ext, model: model)
            case 3, 4:
                model.change(toSize: random.next(5) == 0 ? random.next(2001) : sizes[random.next(sizes.count)])
            case 5, 6:
                await attach(.accepted)
            case 7:
                await attach([Kind.refusedOtherDomain, .appNewer, .appOlder][random.next(3)])
            case 8, 9:
                let accepted = connections.filter { $0.kind == .accepted }
                if !accepted.isEmpty {
                    await connection.detach(accepted[random.next(accepted.count)].link)
                }
            case 10:
                for _ in 0 ..< 2 + random.next(6) {
                    requests.issue(ext, model: model)
                }
            default:
                break
            }
            try await Task.sleep(for: .milliseconds(random.next(5)))
        }

        // no deadlock: every request completes
        let finished = await waitUntil(timeout: 30) { requests.allDone }
        XCTAssertTrue(finished, "\(context): a completion never ran (\(requests.completions.filter { $0 == 0 }.count) of \(requests.completions.count))")
        try await Task.sleep(for: .milliseconds(300))
        XCTAssertEqual(requests.completions.filter { $0 != 1 }.count, 0, "\(context): every completion runs exactly once: \(requests.completions)")
        for (index, issued) in requests.readsAtIssue.enumerated() {
            if let atCompletion = requests.readsAtCompletion[index] {
                XCTAssertGreaterThan(atCompletion, issued, "\(context): request \(index) completed on an update that had read the set before it")
            }
        }

        // updates run one at a time: the sets arrive in the order they were read, whichever connection they go to
        XCTAssertEqual(log.versions, log.versions.sorted(), "\(context): batches of two updates interleaved or overtook each other")

        // the app that refused never got anything but the greeting
        for refused in connections where refused.kind != .accepted {
            XCTAssertEqual(refused.backend.calls, ["hello"], "\(context): \(refused.kind.rawValue) connection \(refused.index) got more than the hello")
            XCTAssertEqual(refused.backend.materializedBatches.count, 0)
        }

        // and what ends it all: the app that connects last has the set as it is
        await attach(.accepted, immediateHello: true)
        let last = connections[connections.count - 1]
        // every accepted hello gets the whole set: that is how we know this one was accepted
        let resent = await waitUntil(timeout: 10) { last.backend.materializedBatches.last?.isLast == true }
        XCTAssertTrue(resent, "\(context): the connection accepted last got the set without anybody asking")
        model.change(toSize: sizes[random.next(sizes.count)])
        let final = expectation(description: "the last update completed")
        ext.materializedItemsDidChange { final.fulfill() }
        await fulfillment(of: [final], timeout: 15)
        let complete = last.backend.materializedBatches.last?.isLast == true
        XCTAssertTrue(complete, "\(context): the last connection ends on a complete set")
        for connection in connections {
            checkReceived(connection, model: model, context)
        }
        let lastSet = lastCompleteSet(last.backend.materializedBatches)
        XCTAssertTrue(lastSet == model.snapshot(model.currentVersion), "\(context): the last connection's last complete set (\(lastSet.count) items) is the set the system has now (\(model.snapshot(model.currentVersion)?.count ?? -1) items)")
    }

    /// The identifiers of the last set that ended with isLast.
    private func lastCompleteSet(_ batches: [(identifiers: [String], isLast: Bool)]) -> [String] {
        var current: [String] = []
        var last: [String] = []
        for batch in batches {
            current += batch.identifiers
            if batch.isLast {
                last = current
                current = []
            }
        }
        return last
    }

    func testRandomInterleavingsKeepTheUpdatesWhole() async throws {
        var seeds: [UInt64] = [1, 2, 3, 4, 5, 6, 7, 8]
        if let fromEnvironment = ProcessInfo.processInfo.environment["FP_STRESS_SEED"].flatMap({ UInt64($0) }) {
            seeds = [fromEnvironment]
        }
        for seed in seeds {
            try await run(seed: seed, steps: 120)
        }
    }

    // MARK: The bounds, with the replies held back

    func testAnyNumberOfRequestsWhileOneUpdateRunsAreOneUpdateAfterIt() async throws {
        let backend = MockBackend()
        let replies = HeldReplies()
        backend.materializedItemsChanged = { _, _, reply in replies.hold(reply) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let model = MaterializedModel()
        model.change(toSize: 1001)
        let items = MaterializedItems(backend: connection, enumerator: { model.enumerator() })
        let requests = 50
        let completions = CompletionCounter(requests + 1)

        items.update { completions.ran(0) }
        let first = await waitUntil { backend.materializedBatches.count == 1 }
        XCTAssertTrue(first)
        model.change(toSize: 3)
        for index in 1 ... requests {
            items.update { completions.ran(index) }
        }
        XCTAssertEqual(model.reads, 1, "nothing read while the first update runs")
        XCTAssertEqual(completions.total, 0)

        replies.releaseAll(andFromNowOn: true)
        let done = await waitUntil { completions.total == requests + 1 }
        XCTAssertTrue(done)
        try await Task.sleep(for: .milliseconds(100))

        XCTAssertEqual(completions.counts, Array(repeating: 1, count: requests + 1), "each completion exactly once")
        XCTAssertEqual(model.reads, 2, "one update running, one waiting: the fifty were one")
        let sent = backend.materializedBatches
        XCTAssertEqual(sent.map(\.identifiers.count), [500, 500, 1, 3], "the first set whole, then the set as it was when the second update started")
        XCTAssertTrue(sent.last?.identifiers == model.snapshot(2))
    }

    func testARequestAfterTheMergedUpdateStartedIsAnUpdateOfItsOwn() async throws {
        let backend = MockBackend()
        let replies = HeldReplies()
        backend.materializedItemsChanged = { _, _, reply in replies.hold(reply) }
        let (connection, _, _, _) = await makeConnectedBackend(backend)
        let model = MaterializedModel()
        model.change(toSize: 2)
        let items = MaterializedItems(backend: connection, enumerator: { model.enumerator() })
        let completions = CompletionCounter(3)

        items.update { completions.ran(0) }
        let first = await waitUntil { backend.materializedBatches.count == 1 }
        XCTAssertTrue(first)
        items.update { completions.ran(1) }
        replies.releaseAll(andFromNowOn: false)
        // the second update has read the set and holds its batch
        let second = await waitUntil { backend.materializedBatches.count == 2 }
        XCTAssertTrue(second)
        model.change(toSize: 4)
        items.update { completions.ran(2) }
        XCTAssertEqual(completions.counts, [1, 0, 0], "the first is done, the others wait")
        replies.releaseAll(andFromNowOn: true)
        let done = await waitUntil { completions.total == 3 }
        XCTAssertTrue(done)

        XCTAssertEqual(completions.counts, [1, 1, 1])
        XCTAssertEqual(backend.materializedBatches.map(\.identifiers.count), [2, 2, 4], "the change after the read is a third update, not lost")
        XCTAssertEqual(model.reads, 3)
    }

    func testARefusedHelloIsNoReasonToSendTheSetAgain() async throws {
        let terminations = Terminations()
        let connection = BackendConnection(domainIdentifier: testDomainIdentifier, timing: fastTiming, ring: Bell().ring, terminate: terminations.terminate)
        let model = MaterializedModel()
        model.change(toSize: 3)
        let directory = try makeTemporaryDirectory(self)
        let ext = FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                        configuration: makeConfiguration(), backend: connection, temporaryDirectory: { directory },
                                        terminate: { _ in XCTFail("terminated") }, materializedEnumerator: { model.enumerator() })
        let live = MockBackend()
        await connection.attach(BackendLink(channel: MockChannel(backend: live)))
        let first = await waitUntil { live.materializedBatches.count == 1 }
        XCTAssertTrue(first, "the accepted hello sent the set")
        XCTAssertEqual(model.reads, 1)

        let refusals: [(String, (Bool, Int, String?, Error?))] = [
            ("another domain", (false, myProtocolVersion, nil, MockBackend.error(.unsupported, "another domain"))),
            ("app newer", (false, myProtocolVersion + 1, "2.0", nil)),
            ("app older", (false, myProtocolVersion - 1, "0.9", nil)),
        ]
        for (name, answer) in refusals {
            let refused = MockBackend()
            refused.hello = { _, _, reply in reply(answer.0, answer.1, answer.2, answer.3) }
            await connection.attach(BackendLink(channel: MockChannel(backend: refused)))
            _ = await waitUntil { refused.helloCount == 1 }
            try await Task.sleep(for: .milliseconds(150))
            XCTAssertEqual(refused.calls, ["hello"], "\(name): nothing for the refused connection")
            XCTAssertEqual(model.reads, 1, "\(name): the set is not read again")
            XCTAssertEqual(live.materializedBatches.count, 1, "\(name): nor sent again to the connection that serves")
        }
        XCTAssertEqual(terminations.reasons.count, 1, "only the newer app ends the extension")

        // an accepted hello does
        let second = MockBackend()
        await connection.attach(BackendLink(channel: MockChannel(backend: second)))
        let resent = await waitUntil { second.materializedBatches.count == 1 }
        XCTAssertTrue(resent)
        XCTAssertEqual(second.materializedBatches.first?.identifiers, ["v1-0", "v1-1", "v1-2"])
        _ = ext
    }

    func testAConnectionThatReplyCameLateNeverGetsAPartOfAnUpdate() async throws {
        // update running on the first connection; the second one is greeted (reply held), then the first is lost;
        // when the second reply comes, the update that had started on the first is over: the second gets its own whole set
        let first = MockBackend()
        let replies = HeldReplies()
        first.materializedItemsChanged = { _, _, reply in replies.hold(reply) }
        let (connection, firstLink, _, _) = await makeConnectedBackend(first)
        let model = MaterializedModel()
        model.change(toSize: 501)
        let directory = try makeTemporaryDirectory(self)
        let ext = FileProviderExtension(domain: NSFileProviderDomain(identifier: NSFileProviderDomainIdentifier(testDomainIdentifier), displayName: "Test"),
                                        configuration: makeConfiguration(), backend: connection, temporaryDirectory: { directory },
                                        terminate: { _ in XCTFail("terminated") }, materializedEnumerator: { model.enumerator() })
        let requests = Requests()
        requests.issue(ext, model: model)
        let sent = await waitUntil { first.materializedBatches.count == 1 }
        XCTAssertTrue(sent)

        let second = MockBackend()
        let helloReply = HeldReplies()
        second.hello = { _, _, reply in helloReply.hold { reply(true, myProtocolVersion, "1.0", nil) } }
        await connection.attach(BackendLink(channel: MockChannel(backend: second)))
        await connection.detach(firstLink)
        let ended = await waitUntil { requests.allDone }
        XCTAssertTrue(ended, "the update on the lost connection ended")
        XCTAssertEqual(second.materializedBatches.count, 0, "greeted but not accepted yet: nothing")
        helloReply.releaseAll(andFromNowOn: true)
        let got = await waitUntil { second.materializedBatches.last?.isLast == true }
        replies.releaseAll(andFromNowOn: true)

        XCTAssertTrue(got)
        XCTAssertEqual(second.materializedBatches.map(\.identifiers.count), [500, 1])
        XCTAssertEqual(first.materializedBatches.map(\.identifiers.count), [500])
        XCTAssertEqual(requests.completions, [1])
    }
}

/// How often each of n completions ran.
final class CompletionCounter: @unchecked Sendable {
    private let lock = NSLock()
    private var _counts: [Int]

    init(_ n: Int) {
        _counts = Array(repeating: 0, count: n)
    }

    var counts: [Int] { lock.withLock { _counts } }
    var total: Int { lock.withLock { _counts.reduce(0, +) } }

    func ran(_ index: Int) {
        lock.withLock { _counts[index] += 1 }
    }
}
