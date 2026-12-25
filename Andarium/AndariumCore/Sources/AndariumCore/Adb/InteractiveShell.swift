// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

/// What the peer of an interactive shell did that the host does not take.
public enum AdbShellLimit: Error, Equatable, Sendable {
    /// More standard error than `AdbInteractiveShell.stderrLimit`.
    case standardError
    /// More messages that carry no media than the budget allows.
    case transport
}

/// A shell command on adb's shell protocol v2 that is read and written while
/// it runs: its standard output comes out of `readStdout`, and bytes for its
/// standard input go in through `writeStdin` from any thread. `AdbStream`
/// serves a caller that writes and then reads; this one serves a stream that
/// stays open, which a reader thread owns and a writer feeds.
///
/// One thread calls `readStdout` (it also answers the peer's data and the
/// acknowledgements of the writes). Any thread calls `writeStdin`; the writes
/// go one at a time, each waiting for the peer to take the one before it, as
/// adb's flow control asks. Every message the shell sends is behind one lock,
/// so a write cannot cut an acknowledgement in two on the transport.
///
/// What the peer says is bounded: standard error is counted and dropped (at
/// most `stderrLimit` bytes in all), and no packet is larger than a message.
public final class AdbInteractiveShell: @unchecked Sendable {
    public static let stderrLimit = 64 * 1024
    /// What the reader takes of traffic that carries no media: a burst of 128
    /// messages, and 8 a second on average (real time). The tool and adbd send
    /// next to none, so a peer that sends more is ending its own stream.
    static let transportBudget = FloodBucket(capacity: 128, perSecond: 8)
    /// ... and at most this many in all between two outputs of the tool, however
    /// slowly they come.
    static let unproductiveLimit = 2048
    /// What the reader does for the peer's messages and packets, whatever they
    /// carry: every message costs an acknowledgement and every standard-output
    /// packet a hand-over, one unit each. A message that is all one-byte packets
    /// is thereby a bounded piece of work. The tool and adbd send tens a second:
    /// a picture of a megabyte in 4 KiB pieces is about 500 units.
    static let workBudget = FloodBucket(capacity: 8192, perSecond: 2048)
    /// How long one message may take to go out, in real time: a message is
    /// a few bytes, and a peer that has not taken it by then has stopped
    /// reading.
    public static let sendWait = Duration.seconds(5)

    private let connection: AdbConnection
    private let localID: UInt32
    private let remoteID: UInt32
    private let sendLock = NSLock()
    private let sendWait: Duration
    private let clock: @Sendable () -> Double
    /// Guards `awaitingOkay` and `ended`; the writer waits on it.
    private let flow = NSCondition()
    private var awaitingOkay = false
    /// When the flow was last cleared (the acknowledgement was taken, or the
    /// write it was for was given up), on the shell's clock: a writer that
    /// waited judges its wait by this, and not by when it woke.
    private var flowClearedAt = 0.0
    private var ended = false
    // The reader thread's own.
    private var transport = AdbInteractiveShell.transportBudget
    private var work = AdbInteractiveShell.workBudget
    private var unproductive = 0
    private var decoder = ShellV2OutputDecoder()
    private var queued = PacketQueue()
    /// When the message that carried what is queued was received, and when the one that closed
    /// the stream was (the caller's clock).
    private var queuedAt = 0.0
    private var closedAt: Double?
    private var stderrSeen = 0
    private var exit: Int?
    /// Shell packets the reader has taken, for tests that bound its work.
    private(set) var packetsHandled = 0

    /// Opens `command` as a shell stream with the v2 protocol. The connection
    /// must not carry another stream while this one lives.
    public init(
        connection: AdbConnection, command: String, sendWait: Duration = AdbInteractiveShell.sendWait,
        clock: @escaping @Sendable () -> Double = { MonotonicClock.suspendingSeconds() }
    ) throws {
        let stream = try connection.open(AdbConnection.shellService(command))
        self.connection = connection
        self.sendWait = sendWait
        self.clock = clock
        localID = stream.localID
        remoteID = stream.remoteID
    }

    /// The command's exit status, once its stream has said it.
    public var exitStatus: Int? { flow.withLock { exit } }

    // MARK: Reading

    /// The next standard output of the command, or nil when the stream has
    /// ended. Blocks. Call it from one thread. It is given as it comes: the
    /// output of a message is given together, whatever packets it holds, and a
    /// packet that spans messages is given in as many pieces, the first as
    /// soon as its first bytes are in, so that whoever reads frames out of the
    /// bytes counts a frame's time from its beginning.
    public func readStdout() throws -> Data? {
        try readStdout(stamp: { 0 }).data
    }

    /// As `readStdout()`, with the time `stamp` gave when the message that
    /// carried the output was received (or the one that closed the stream): at
    /// the moment it was taken, before the reader did anything for it, an
    /// acknowledgement included, which a peer that is slow to take it holds up.
    public func readStdout(stamp: () -> Double) throws -> (data: Data?, receivedAt: Double) {
        while true {
            if !queued.isEmpty { return (queued.removeFirst(), queuedAt) }
            if flow.withLock({ ended }) { return (nil, closedAt ?? stamp()) }
            let message = try connection.receive()
            // Everything below that is not media is charged to the budget of
            // `AdbInteractiveShell.transportBudget`: the loop has no other limit,
            // since the tool may be silent for as long as nothing plays.
            guard message.arg1 == localID else {
                try charge()
                continue
            }
            switch message.command {
            case AdbWire.write:
                let receivedAt = stamp()
                try chargeWork()
                try send(AdbMessage(command: AdbWire.okay, arg0: localID, arg1: remoteID))
                let pieces = try decoder.feed(message.payload)
                if pieces.isEmpty {
                    // The head of a standard-output packet (a header, and no more) is
                    // progress toward a frame, however small the message; an empty
                    // message or the bytes of any other packet carry nothing.
                    if !message.payload.isEmpty, decoder.pendingID == ShellPacket.stdout {
                        unproductive = 0
                    } else {
                        try charge()
                    }
                }
                var output = Data()
                for piece in pieces {
                    switch piece {
                    case .stdout(let bytes, let begins):
                        // Standard output is given on as it comes, a packet's first bytes
                        // before its last: the unit of work is the packet's hand-over.
                        if begins {
                            packetsHandled += 1
                            try chargeWork()
                        }
                        output.append(bytes)
                        unproductive = 0
                    case .packet(let packet):
                        packetsHandled += 1
                        switch packet.id {
                        case ShellPacket.stderr:
                            try charge()
                            stderrSeen += packet.data.count
                            if stderrSeen > Self.stderrLimit {
                                throw AdbShellLimit.standardError
                            }
                        case ShellPacket.exit:
                            let status = packet.data.first.map(Int.init)
                            flow.withLock { exit = status }
                            try charge()
                        default:
                            // An empty standard-output packet, or one of any other kind.
                            try charge()
                        }
                    }
                }
                // What one message carried is given out together: it came at one moment, and
                // whoever reads frames out of it counts each frame's time from that moment, not
                // from the moment it gets to the part of the message the frame is in.
                if !output.isEmpty {
                    queued.append(output)
                    queuedAt = receivedAt
                }
            case AdbWire.okay:
                // The acknowledgement of a write is the one an awaiting writer expects.
                let awaited = flow.withLock { () -> Bool in
                    let was = awaitingOkay
                    if was { clearFlow() }
                    return was
                }
                if !awaited { try charge() }
            case AdbWire.close:
                closedAt = stamp()
                flow.withLock {
                    ended = true
                    flow.broadcast()
                }
                // Answer the close; the peer may already be gone.
                _ = try? send(AdbMessage(command: AdbWire.close, arg0: localID, arg1: remoteID))
            default:
                try charge()
            }
        }
    }

    /// One unit of the reader's own work (a message taken, a packet handed over).
    private func chargeWork() throws {
        guard work.take(1, at: clock()) else { throw AdbShellLimit.transport }
    }

    /// One message of the kind that carries no media: empty and unknown
    /// packets, an acknowledgement nobody awaits, a message of another stream,
    /// a command adbd has no reason to send.
    private func charge() throws {
        // Over the rate, or too many in all since the last output of the tool.
        unproductive += 1
        guard transport.take(1, at: clock()), unproductive <= Self.unproductiveLimit else {
            throw AdbShellLimit.transport
        }
    }

    // MARK: Writing

    /// Sends `data` to the command's standard input, once the peer has taken
    /// the write before it. Throws `AdbError.timedOut` when it has not within
    /// `wait` of real time, and `streamClosed` when the stream ended.
    public func writeStdin(_ data: Data, wait: Duration) throws {
        _ = try writeStdin(data, wait: wait, admit: { true })
    }

    /// As `writeStdin(_:wait:)`, unless `admit` says no. `admit` is asked once,
    /// at the moment the first bytes are handed to the transport, which is after
    /// the wait for the write before and with the send lock held: a command that
    /// was given up on, or overtaken, while it waited is not sent. Returns false
    /// then, with nothing sent and the flow free. Once `admit` has said yes the
    /// whole of `data` goes (a cut command would corrupt the stream).
    public func writeStdin(_ data: Data, wait: Duration, admit: () -> Bool) throws -> Bool {
        let components = wait.components
        let deadline = MonotonicDeadline(
            after: Double(components.seconds) + Double(components.attoseconds) / 1e18, now: clock)
        var offset = data.startIndex
        var asked = false
        repeat {
            let end = min(offset + ShellV2Decoder.maxPacket - 5, data.endIndex)
            let encoded = ShellPacket(id: ShellPacket.stdin, data: data[offset..<end]).encoded()
            // The shell packets are a byte stream over the WRTE messages, which
            // adbd reads across their edges: a message holds at most what the
            // connection negotiated, whatever the packet's size.
            var sent = encoded.startIndex
            while sent < encoded.endIndex {
                let stop = min(sent + connection.maxData, encoded.endIndex)
                try flow.withLock {
                    var waited = false
                    while awaitingOkay, !ended {
                        waited = true
                        try deadline.wait(on: flow)
                    }
                    if ended { throw AdbError.streamClosed }
                    // The wait is judged by when the flow was cleared. One that ran out
                    // stays out when the acknowledgement took the lock before the writer
                    // did; one that did not run out is not made to by a late wake.
                    if waited, deadline.isOver(at: flowClearedAt) { throw AdbError.timedOut }
                    awaitingOkay = true
                }
                let message = AdbMessage(command: AdbWire.write, arg0: localID, arg1: remoteID, payload: encoded[sent..<stop])
                let went: Bool
                do {
                    went = try send(message, admit: asked ? { true } : admit)
                } catch {
                    flow.withLock { clearFlow() }
                    throw error
                }
                asked = true
                guard went else {
                    // Nothing was sent: no acknowledgement is coming.
                    flow.withLock { clearFlow() }
                    return false
                }
                sent = stop
            }
            offset = end
        } while offset < data.endIndex
        return true
    }

    /// The flow is clear for the next write, now (`flow` held).
    private func clearFlow() {
        awaitingOkay = false
        flowClearedAt = clock()
        flow.broadcast()
    }

    // MARK: Ending

    /// Ends the stream politely, from the reader's thread when it is done.
    public func close() {
        let wasEnded = flow.withLock { () -> Bool in
            defer {
                ended = true
                flow.broadcast()
            }
            return ended
        }
        if !wasEnded { try? send(AdbMessage(command: AdbWire.close, arg0: localID, arg1: remoteID)) }
    }

    /// Ends the connection from any thread, which wakes a `readStdout` blocked
    /// on it.
    public func abort() {
        flow.withLock {
            ended = true
            flow.broadcast()
        }
        connection.transport.shutdown()
    }

    /// Sends one message within `sendWait`, the wait for the lock included: a
    /// peer that has stopped reading holds the socket's write, and the deadline
    /// ends the connection, which wakes it and every send behind it. `admit` is
    /// asked with the lock held, just before the message is handed to the
    /// transport; false sends nothing. Only one of the send and its deadline
    /// wins: a send whose deadline the monitor took first reports `timedOut`,
    /// whether or not the bytes went, because the abort is on its way.
    @discardableResult
    private func send(_ message: AdbMessage, admit: () -> Bool = { true }) throws -> Bool {
        let deadline = SendDeadline(after: sendWait) { [weak self] in self?.abort() }
        let went: Bool
        do {
            went = try sendLock.withLock { () -> Bool in
                guard admit() else { return false }
                try connection.send(message)
                return true
            }
        } catch {
            if !deadline.finish() { throw AdbError.timedOut }
            throw error
        }
        guard deadline.finish() else { throw AdbError.timedOut }
        return went
    }
}

/// A point on the monotonic clock: a change of the calendar clock moves it
/// neither way.
struct MonotonicDeadline {
    private let due: Double
    private let now: @Sendable () -> Double

    init(after seconds: Double, now: @escaping @Sendable () -> Double = { MonotonicClock.suspendingSeconds() }) {
        self.now = now
        due = now() + max(seconds, 0)
    }

    var remaining: Double { due - now() }

    /// Whether `time` (a reading of the same clock) is at or after the deadline.
    func isOver(at time: Double) -> Bool { time >= due }

    /// Waits on `condition` (locked by the caller) for a signal, or until the
    /// deadline: throws `AdbError.timedOut` once it has passed. The wait is cut
    /// into slices, so that it is the monotonic clock that decides.
    func wait(on condition: NSCondition) throws {
        let left = remaining
        guard left > 0 else { throw AdbError.timedOut }
        _ = condition.wait(until: Date(timeIntervalSinceNow: min(left, 0.25)))
    }
}

/// What the reader has taken that is not yet given out, first in first out,
/// with removal in constant time (an index, and a compaction of the front once
/// it is the larger half).
struct PacketQueue {
    private var items: [Data] = []
    private var head = 0
    /// Elements moved by compactions, which a test bounds.
    private(set) var moves = 0

    var isEmpty: Bool { head == items.count }
    var count: Int { items.count - head }

    mutating func append(_ data: Data) {
        items.append(data)
    }

    mutating func removeFirst() -> Data {
        let first = items[head]
        items[head] = Data()
        head += 1
        if head == items.count {
            items.removeAll(keepingCapacity: true)
            head = 0
        } else if head >= 1024, head * 2 >= items.count {
            moves += items.count - head
            items.removeFirst(head)
            head = 0
        }
        return first
    }
}

/// Calls `onFire` once, `wait` of real time from now, unless it is finished
/// first. The deadline of a send is what ends a stream whose peer stopped
/// reading, so it runs on a thread of its own and never waits for a dispatch
/// queue, whose pool a host busy with blocking work can hold for a long time.
private final class SendDeadline: @unchecked Sendable {
    private let key: UInt64
    private let monitor: SendDeadlineMonitor

    init(after wait: Duration, monitor: SendDeadlineMonitor = .shared, onFire: @escaping @Sendable () -> Void) {
        let components = wait.components
        let seconds = Double(components.seconds) + Double(components.attoseconds) / 1e18
        self.monitor = monitor
        key = monitor.add(after: seconds, onFire)
    }

    /// Ends the deadline; false when the monitor had taken it first, so that
    /// its abort runs or ran.
    func finish() -> Bool { monitor.remove(key) }
}

/// The one thread that serves every send deadline. A deadline's work is the
/// abort of a connection, which does not block. The clock is the monotonic one
/// (a change of the calendar clock cannot postpone a let-go) and the thread
/// looks at it at least four times a second while a deadline waits. An entry
/// has one owner at a time: `remove` and the monitor's taking of it exclude
/// each other.
final class SendDeadlineMonitor: @unchecked Sendable {
    static let shared = SendDeadlineMonitor()

    private let condition = NSCondition()
    private let now: @Sendable () -> Double
    private var entries: [UInt64: (due: Double, work: @Sendable () -> Void)] = [:]
    private var nextKey: UInt64 = 0
    private var running = false
    private var stopped = false

    init(now: @escaping @Sendable () -> Double = { MonotonicClock.suspendingSeconds() }) {
        self.now = now
    }

    func add(after seconds: Double, _ work: @escaping @Sendable () -> Void) -> UInt64 {
        condition.lock()
        defer { condition.unlock() }
        nextKey += 1
        entries[nextKey] = (now() + max(seconds, 0), work)
        if !running, !stopped {
            running = true
            let thread = Thread { [self] in serve() }
            thread.name = "andarium.adb.send-deadlines"
            thread.qualityOfService = .userInitiated
            thread.start()
        }
        condition.signal()
        return nextKey
    }

    /// Takes the entry away: true when it was still the caller's, false when
    /// the monitor had taken it (its work runs or ran). An entry whose time was
    /// over when the caller claims it is the monitor's, whether or not the
    /// thread has looked at it yet (it may be busy with another's work): its
    /// work runs here, and the caller is told it lost.
    func remove(_ key: UInt64) -> Bool {
        condition.lock()
        guard let entry = entries.removeValue(forKey: key) else {
            condition.unlock()
            return false
        }
        let over = entry.due <= now()
        condition.unlock()
        guard over else { return true }
        entry.work()
        return false
    }

    /// Ends the thread, for a monitor of a test.
    func stop() {
        condition.lock()
        stopped = true
        condition.broadcast()
        condition.unlock()
    }

    private func serve() {
        condition.lock()
        while !stopped {
            let current = now()
            let due = entries.filter { $0.value.due <= current }
            if !due.isEmpty {
                for key in due.keys { entries.removeValue(forKey: key) }
                condition.unlock()
                for entry in due.values.sorted(by: { $0.due < $1.due }) { entry.work() }
                condition.lock()
            } else if let next = entries.values.map(\.due).min() {
                _ = condition.wait(until: Date(timeIntervalSinceNow: min(max(next - current, 0), 0.25)))
            } else {
                condition.wait()
            }
        }
        condition.unlock()
    }
}

/// A `MediaBridgePipe` over an interactive shell: the tool's standard output
/// and input, with the session's watchdog limiting how long a read waits.
public final class AdbShellPipe: MediaBridgePipe, @unchecked Sendable {
    /// How long a write waits for the tool to take the one before it, in real
    /// time: the tool answers a command in milliseconds.
    public static let writeWait = Duration.seconds(5)

    private let shell: AdbInteractiveShell
    private let watchdog: AdbWatchdog?

    public init(shell: AdbInteractiveShell, watchdog: AdbWatchdog?) {
        self.shell = shell
        self.watchdog = watchdog
    }

    public func read(limit: Duration?) throws -> Data? {
        try read(limit: limit, stamp: { 0 }).data
    }

    public func read(limit: Duration?, stamp: () -> Double) throws -> MediaBridgeChunk {
        if let limit { watchdog?.arm(idle: limit) } else { watchdog?.disarm() }
        defer { watchdog?.disarm() }
        do {
            let read = try shell.readStdout(stamp: stamp)
            return MediaBridgeChunk(data: read.data, receivedAt: read.receivedAt)
        } catch let limit as AdbShellLimit {
            // What the peer did that the host does not take is a violation of
            // the stream, whatever the session makes of the connection.
            switch limit {
            case .standardError: throw MediaBridgeViolation.flood(.standardError)
            case .transport: throw MediaBridgeViolation.flood(.transport)
            }
        } catch {
            // The watchdog ended the connection at the limit.
            if limit != nil, watchdog?.currentCause == .timedOut { throw MediaBridgePipeError.timedOut }
            throw error
        }
    }

    public func write(_ data: Data) throws {
        try shell.writeStdin(data, wait: Self.writeWait)
    }

    public func write(_ data: Data, ifStillWanted admit: () -> Bool) throws -> Bool {
        try shell.writeStdin(data, wait: Self.writeWait, admit: admit)
    }

    public func close() {
        shell.abort()
    }
}

/// Starts the tool over adb: one session of its own, which connects, starts
/// `kernarium_media serve`, and lives as long as the stream.
public struct AdbMediaBridgeLink: MediaBridgeLink {
    private let connector: any AdbConnector
    private let signer: (any AdbSigner)?
    private let clock: GuestRunClock

    public init(connector: any AdbConnector, signer: (any AdbSigner)?, clock: GuestRunClock) {
        self.connector = connector
        self.signer = signer
        self.clock = clock
    }

    public func makeAttempt() -> any MediaBridgeAttempt {
        AdbMediaBridgeAttempt(session: AdbSession(connector: connector, signer: signer, clock: clock))
    }
}

final class AdbMediaBridgeAttempt: MediaBridgeAttempt, @unchecked Sendable {
    private let session: AdbSession

    init(session: AdbSession) {
        self.session = session
    }

    func run(version: Int, helloWithin: Double, _ body: (any MediaBridgePipe) throws -> Void) throws {
        // A violation the body found is the stream's verdict. The session turns
        // every error of a connection its watchdog ended into a plain timeout
        // (a stall the client found is one), so the verdict is kept here and
        // thrown again, whatever the session made of it.
        let verdict = Verdict()
        let began = session.clock.seconds
        do {
            try session.run { connection in
                // Opening the shell is part of the time HELLO is owed in: the
                // watchdog ends a request that adbd never answers.
                let left = helloWithin - (session.clock.seconds - began)
                guard left > 0 else {
                    verdict.set(.stalled)
                    throw MediaBridgeViolation.stalled
                }
                session.watchdog.arm(idle: nil, overall: .milliseconds(Int64((left * 1000).rounded(.up))))
                let shell: AdbInteractiveShell
                do {
                    shell = try AdbInteractiveShell(
                        connection: connection, command: MediaBridgeProtocol.startCommand(version: version))
                } catch {
                    if session.watchdog.currentCause == .timedOut { verdict.set(.stalled) }
                    throw error
                }
                session.watchdog.disarm()
                defer { shell.close() }
                do {
                    try body(AdbShellPipe(shell: shell, watchdog: session.watchdog))
                } catch let violation as MediaBridgeViolation {
                    verdict.set(violation)
                    throw violation
                }
            }
        } catch {
            if let violation = verdict.violation { throw violation }
            throw error
        }
    }

    private final class Verdict: @unchecked Sendable {
        private let lock = NSLock()
        private var found: MediaBridgeViolation?
        var violation: MediaBridgeViolation? { lock.withLock { found } }
        func set(_ violation: MediaBridgeViolation) { lock.withLock { found = found ?? violation } }
    }

    func cancel() {
        session.cancel()
    }
}
