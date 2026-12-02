// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

// MARK: - What the client runs on

/// One stream to the tool: bytes the tool wrote, and bytes for its standard
/// input. `read` blocks, on the thread of the stream's own; `write` and `close`
/// may be called from any thread meanwhile, and `close` wakes a `read`.
public protocol MediaBridgePipe: AnyObject, Sendable {
    /// The next bytes the tool wrote, or nil when the tool ended its output.
    /// Waits at most `limit` of the guest's running time for them (nil: no
    /// limit) and throws `MediaBridgePipeError.timedOut` when none come.
    func read(limit: Duration?) throws -> Data?
    /// As `read(limit:)`, with the time at which the bytes were received, taken
    /// by calling `stamp` (the client's clock) when the pipe took the message
    /// that carried them, before it did anything else for it: acknowledging it
    /// is work of the host's, and a peer that keeps the host waiting must not
    /// move a frame's time, or the end of a stream, by that wait. A pipe that
    /// has no such moment of its own (a scripted one) stamps when it returns.
    func read(limit: Duration?, stamp: () -> Double) throws -> MediaBridgeChunk
    /// Writes to the tool's input, within a bound.
    func write(_ data: Data) throws
    /// Writes to the tool's input unless `admit` says no at the moment the
    /// bytes are handed to the transport, which is after the wait for the
    /// transport's flow control, and returns whether they were. `admit` is
    /// called at most once, from the writing thread, and a `true` from it is
    /// the point after which the write is owed. It must be quick and must not
    /// call back into the pipe.
    func write(_ data: Data, ifStillWanted admit: () -> Bool) throws -> Bool
    func close()
}

/// What a read of the pipe gives: the bytes, or nil where the tool ended its
/// output, and the time at which they (or the end) were received.
public struct MediaBridgeChunk: Sendable {
    public var data: Data?
    public var receivedAt: Double

    public init(data: Data?, receivedAt: Double) {
        self.data = data
        self.receivedAt = receivedAt
    }
}

extension MediaBridgePipe {
    public func read(limit: Duration?, stamp: () -> Double) throws -> MediaBridgeChunk {
        let data = try read(limit: limit)
        return MediaBridgeChunk(data: data, receivedAt: stamp())
    }

    public func write(_ data: Data, ifStillWanted admit: () -> Bool) throws -> Bool {
        guard admit() else { return false }
        try write(data)
        return true
    }
}

public enum MediaBridgePipeError: Error, Equatable, Sendable {
    case timedOut
}

/// One start of the tool: it connects, starts the tool, hands the stream to
/// `body` on the calling thread, and closes everything when `body` ends.
public protocol MediaBridgeAttempt: AnyObject, Sendable {
    /// `helloWithin` is how long, in seconds of the guest's running time from
    /// the call, the tool has to be started and to say HELLO: connecting and
    /// opening the shell are part of it.
    func run(version: Int, helloWithin: Double, _ body: (any MediaBridgePipe) throws -> Void) throws
    /// Ends the attempt from any thread, in whatever phase it is.
    func cancel()
}

public protocol MediaBridgeLink: Sendable {
    func makeAttempt() -> any MediaBridgeAttempt
}

/// The clock and the timers of the client. One clock serves every deadline of
/// the client: the hold of a NOW for its turn, a command's answer time and the
/// wait before the tool is started again are all seconds of the guest's
/// running time. The guest cannot answer, write or run while it is paused, and
/// the clock the other limits of the stream use (`AdbWatchdog`) is the same, so
/// a paused guest neither expires a command nor lets a backoff run out, and
/// costs no wake-up at all.
public protocol MediaBridgeTimers: Sendable {
    /// Seconds on a clock that does not go back: the guest's running time.
    func now() -> Double
    /// Runs `work` once, after `seconds` of that clock, on a queue of its own;
    /// the time stands still while the guest is paused. `schedule` never runs
    /// its work before it returns. The result cancels it.
    func schedule(after seconds: Double, _ work: @escaping @Sendable () -> Void) -> @Sendable () -> Void
}

/// Timers on `GuestRunClock`. One host timer is armed at a time, for the
/// soonest of them, and none while the clock is paused: the resume of the
/// clock arms it again for what is left of the running time.
public final class SystemMediaBridgeTimers: MediaBridgeTimers, @unchecked Sendable {
    private struct Entry {
        var target: Double
        var work: @Sendable () -> Void
    }

    private let clock: GuestRunClock
    private let queue = DispatchQueue(label: "andarium.media-bridge.timers", qos: .utility)
    private let lock = NSLock()
    private var entries: [Int: Entry] = [:]
    private var nextEntry = 0
    /// The host timer in flight, and the clock time it was armed for.
    private var armed: CancelFlag?
    private var armedFor: Double?
    private var stopObserving: (@Sendable () -> Void)?

    public init(clock: GuestRunClock) {
        self.clock = clock
        let queue = self.queue
        stopObserving = clock.observeResume { [weak self] in
            guard let self else { return }
            queue.async { self.rearm() }
        }
    }

    deinit {
        stopObserving?()
        armed?.cancel()
    }

    public func now() -> Double { clock.seconds }

    public func schedule(after seconds: Double, _ work: @escaping @Sendable () -> Void) -> @Sendable () -> Void {
        let id = lock.withLock { () -> Int in
            nextEntry += 1
            entries[nextEntry] = Entry(target: clock.seconds + max(seconds, 0), work: work)
            return nextEntry
        }
        queue.async { [self] in rearm() }
        return { [weak self] in
            self?.lock.withLock { _ = self?.entries.removeValue(forKey: id) }
        }
    }

    /// Arms the host timer for the soonest entry, or none while the clock is
    /// paused or nothing waits. On the timers' queue.
    private func rearm() {
        lock.withLock {
            guard let soonest = entries.values.map(\.target).min(), !clock.isPaused else {
                armed?.cancel()
                armed = nil
                armedFor = nil
                return
            }
            if armed != nil, armedFor == soonest { return }
            armed?.cancel()
            let flag = CancelFlag()
            armed = flag
            armedFor = soonest
            let delay = max(soonest - clock.seconds, 0)
            queue.asyncAfter(deadline: .now() + delay) { [weak self] in
                if !flag.isCancelled { self?.fire(flag) }
            }
        }
    }

    /// The host timer came: what is due on the guest's clock runs, and the
    /// rest waits for its running time (which a pause may have cut short).
    private func fire(_ flag: CancelFlag) {
        let due = lock.withLock { () -> [@Sendable () -> Void] in
            if armed === flag {
                armed = nil
                armedFor = nil
            }
            let now = clock.seconds
            let ready = entries.filter { $0.value.target <= now }
            for id in ready.keys { entries.removeValue(forKey: id) }
            return ready.values.map(\.work)
        }
        rearm()
        for work in due { work() }
    }
}

private final class CancelFlag: @unchecked Sendable {
    private let lock = NSLock()
    private var cancelled = false
    var isCancelled: Bool { lock.withLock { cancelled } }
    func cancel() { lock.withLock { cancelled = true } }
}

/// How long the client waits for what the tool owes it, in seconds of the
/// guest's running time.
public struct MediaBridgeLimits: Equatable, Sendable {
    /// From the stream's start to HELLO: the tool starts a Java runtime, which a
    /// guest under load takes seconds to do.
    public var helloWithin = 20.0
    /// A frame that has begun must go on: this long without a byte.
    public var frameIdle = 5.0
    /// A frame must complete within this long of its first byte.
    public var frameTotal = 10.0
    /// A command's RESULT.
    public var commandTimeout = 5.0
    /// Commands that wait for a RESULT at once.
    public var commandsInFlight = 8

    public static let standard = MediaBridgeLimits()

    public init() {}
}

// MARK: - The client

/// The host's client of the media reader tool: it starts the tool when the
/// first media plays, reads its frames through the decoder that holds every
/// bound again, keeps the session the tool reports, and sends it commands. It
/// is the `MediaSource` an image that carries the tool gets (`MediaPassthrough`).
///
/// - Threads. The stream runs on a thread of its own, which blocks in `read`;
///   commands are written from a serial queue; the callers (`read`, `send`,
///   `reset`) return at once and never wait for the guest, so the main actor is
///   never held. Every field is behind one lock that is never held across a
///   call out.
/// - What a read says. Before the tool has said anything of the session: that
///   the host does not know (`unreadable`), which leaves what the host knew as
///   it was. From its NOW frames: the session, or none. After a stream that
///   broke the protocol, or that the host gave up on: no media.
/// - Restarts. A stream that ends is started again by the next read after
///   `MediaBridgeRestartPolicy`'s wait; the client tells its observer when the
///   wait is over, so that a read comes. It gives up after eight failures in a
///   row, until the run begins again (`reset`).
public final class MediaBridgeClient: MediaSource, @unchecked Sendable {
    private struct Pending {
        var continuation: CheckedContinuation<MediaSendResult, Never>
        var cancelTimeout: @Sendable () -> Void
        /// The session the command names, and the stream it was admitted on:
        /// both are checked again when it is written.
        var package: String
        var generation: Int
        var pipe: any MediaBridgePipe
        /// The write has begun: only then can a RESULT answer it.
        var written = false
        /// The write is in the pipe and has not come back.
        var writing = false
    }

    private enum End {
        /// The tool or the connection ended.
        case closed
        case failed
        case violation(MediaBridgeViolation)
    }

    private let link: any MediaBridgeLink
    private let timers: any MediaBridgeTimers
    private let limits: MediaBridgeLimits
    private let writes = DispatchQueue(label: "andarium.media-bridge.write", qos: .userInitiated)
    private let lock = NSLock()

    private var generation = 0
    private var wanted = false
    private var running = false
    private var attempt: (any MediaBridgeAttempt)?
    private var pipe: (any MediaBridgePipe)?
    private var helloAt: Double?
    private var model = MediaBridgeModel()
    private var policy = MediaBridgeRestartPolicy()
    private var noMedia = false
    private var changeHandler: (@Sendable () -> Void)?
    private var commands: [UInt32: Pending] = [:]
    /// Writes admitted and not yet finished, including those whose callers
    /// have their answer already: the bound of `commandsInFlight` counts these
    /// too, so a peer that takes each write slowly cannot grow the queue.
    private var queuedWrites = 0
    private var nextCommandID: UInt32 = 1
    private var cancelHold: (@Sendable () -> Void)?
    private var cancelWake: (@Sendable () -> Void)?
    private var started = 0
    private var lastViolation: MediaBridgeViolation?

    public init(link: any MediaBridgeLink, timers: any MediaBridgeTimers, limits: MediaBridgeLimits = .standard) {
        self.link = link
        self.timers = timers
        self.limits = limits
    }

    deinit {
        // A stream still running holds the client alive, so this is a client
        // that never started one or one that has been reset already.
        attempt?.cancel()
    }

    // MARK: Observation

    /// Streams started since the client was made (a test reads it).
    public var streamsStarted: Int { lock.withLock { started } }
    /// What ended the last stream that broke the protocol (a test reads it).
    public var lastViolationSeen: MediaBridgeViolation? { lock.withLock { lastViolation } }
    /// Whether HELLO of the running stream has come.
    public var isLive: Bool { lock.withLock { helloAt != nil && pipe != nil } }

    /// `changed` is called, with the client's lock held, when what the client
    /// would answer a read has changed or a restart is due (and never for a
    /// stream a reset has ended): it must be quick and must not call back into
    /// the client.
    public func observe(_ changed: @escaping @Sendable () -> Void) {
        lock.withLock { changeHandler = changed }
    }

    /// The picture the shown session names, as the tool sent it. `id` is the
    /// session's `artworkID`, the host's token of the frame it received (the
    /// tool's own id can repeat for another picture and is never a key).
    public func artwork(id: UInt32) -> MediaBridgeArtwork? {
        lock.withLock { model.artwork(id: id) }
    }

    // MARK: MediaSource

    // The channel cancels the task of a call whose run ended (`MediaSource`):
    // a call entered after that starts no tool and writes nothing, and a send
    // that waits for its answer ends at once and delivers no result of the
    // run that ended, which nobody is waiting for.

    public func read() async throws -> MediaReading {
        try Task.checkCancellation()
        // The task may have been cancelled (its run ended) between the check
        // and the lock, and the effect, a tool started, is looked at again
        // under the lock. The channel cancels before it resets the source.
        return try lock.withLock {
            guard !Task.isCancelled else { throw CancellationError() }
            wanted = true
            startIfAllowed()
            if model.hasReading { return model.reading }
            if noMedia { return MediaReading(outcome: .session(nil)) }
            return MediaReading(outcome: .unreadable)
        }
    }

    public func send(_ op: AndroidMediaOp, to package: String) async throws -> MediaSendResult {
        try Task.checkCancellation()
        let slot = CancelSlot()
        let result = await withTaskCancellationHandler {
            await sendAwaiting(op, to: package, slot: slot)
        } onCancel: {
            slot.cancel { [weak self] id in self?.complete(id, .failed) }
        }
        try Task.checkCancellation()
        return result
    }

    /// The command of a task that was cancelled, found by its id once it has one.
    private final class CancelSlot: @unchecked Sendable {
        private let lock = NSLock()
        private var id: UInt32?
        private var cancelled = false

        /// The command has its id; true when the task was cancelled before.
        func admit(_ id: UInt32) -> Bool {
            lock.withLock {
                self.id = id
                return cancelled
            }
        }

        func cancel(_ end: (UInt32) -> Void) {
            let id = lock.withLock { () -> UInt32? in
                cancelled = true
                return self.id
            }
            if let id { end(id) }
        }
    }

    private func sendAwaiting(_ op: AndroidMediaOp, to package: String, slot: CancelSlot) async -> MediaSendResult {
        await withCheckedContinuation { continuation in
            enum Plan {
                case answer(MediaSendResult)
                case write(any MediaBridgePipe, Data, UInt32, Int)
            }
            let plan = lock.withLock { () -> Plan in
                // The command names the session the host shows and no other, which
                // the host checks as the tool does.
                guard helloAt != nil, let pipe, model.shownPackage == package, MediaSession.isPackageName(package)
                else { return .answer(.noSuchSession) }
                // The bound counts the answers awaited and the writes still queued.
                guard commands.count < limits.commandsInFlight, queuedWrites < limits.commandsInFlight
                else { return .answer(.failed) }
                let id = nextCommandID
                nextCommandID &+= 1
                guard let frame = MediaBridgeEncoder.frame(for: MediaBridgeCommand(id: id, asking: op, of: package))
                else { return .answer(.failed) }
                let cancel = timers.schedule(after: limits.commandTimeout) { [weak self] in self?.expire(id) }
                commands[id] = Pending(
                    continuation: continuation, cancelTimeout: cancel, package: package, generation: generation,
                    pipe: pipe)
                queuedWrites += 1
                return .write(pipe, frame, id, generation)
            }
            switch plan {
            case .answer(let result):
                continuation.resume(returning: result)
            case .write(let pipe, let frame, let id, let mine):
                // Cancelled before it had an id: the answer is given now, and the
                // write that finds no command skips itself.
                if slot.admit(id) { complete(id, .failed) }
                writes.async { [weak self] in self?.transmit(frame, id: id, over: pipe, generation: mine) }
            }
        }
    }

    /// The write of a command, on the writer's queue. The command is owed to the
    /// tool from the moment its bytes are handed to the transport, which is
    /// after the wait for the transport's flow control, and not before: until
    /// then its caller may be answered (cancelled, timed out, the stream ended)
    /// or the session it names may stop being the one shown, and then nothing
    /// is written. The decision is taken twice: here, as the command leaves the
    /// queue (a command for a session that is no longer shown is refused before
    /// it can wait for the tool to take the one before it, which a stream of
    /// the session now shown would pay for), and by `admitWrite`, under the
    /// client's lock, by the pipe at the moment of hand-over.
    private func transmit(_ frame: Data, id: UInt32, over pipe: any MediaBridgePipe, generation mine: Int) {
        enum Check {
            case go
            /// Its caller has its answer, or the stream is not this one's any more.
            case gone
            /// The session it names is not the one shown.
            case refused
        }
        // The write counts in the bound until it is over, a blocked one included.
        defer { lock.withLock { queuedWrites -= 1 } }
        let check = lock.withLock { () -> Check in
            guard generation == mine, self.pipe === pipe, helloAt != nil, let pending = commands[id],
                  pending.generation == mine
            else { return .gone }
            return model.shownPackage == pending.package ? .go : .refused
        }
        switch check {
        case .gone:
            return
        case .refused:
            complete(id, .noSuchSession)
            return
        case .go:
            break
        }
        do {
            let handedOver = try pipe.write(frame, ifStillWanted: { [self] in admitWrite(id, over: pipe, generation: mine) })
            if handedOver {
                lock.withLock { commands[id]?.writing = false }
            } else {
                // Not written: its caller has its answer already, or the session is gone.
                complete(id, .noSuchSession)
            }
        } catch {
            // A tool that does not take its input is a stream to end.
            complete(id, .failed)
            pipe.close()
        }
    }

    /// The last look before a command's bytes go: the command is still its
    /// caller's, on this stream, and for the session that is shown. True marks
    /// it written (an answer to it is an answer from then on) and writing (a
    /// timeout ends the pipe from then on).
    private func admitWrite(_ id: UInt32, over pipe: any MediaBridgePipe, generation mine: Int) -> Bool {
        lock.withLock {
            guard generation == mine, self.pipe === pipe, helloAt != nil, let pending = commands[id],
                  pending.generation == mine, model.shownPackage == pending.package
            else { return false }
            commands[id]?.written = true
            commands[id]?.writing = true
            return true
        }
    }

    /// A command's time is over: its caller is answered, and a write of it that
    /// is still stuck in the pipe is let go of, which ends the stream and wakes
    /// the writer (a peer that has stopped reading would hold it for ever).
    private func expire(_ id: UInt32) {
        let pending = lock.withLock { commands.removeValue(forKey: id) }
        guard let pending else { return }
        pending.cancelTimeout()
        if pending.writing { pending.pipe.close() }
        pending.continuation.resume(returning: .failed)
    }

    /// A guest run began or ended, or the guest restarted: the stream ends and
    /// nothing of it carries over.
    public func reset() {
        struct Taken {
            var attempt: (any MediaBridgeAttempt)?
            var pipe: (any MediaBridgePipe)?
            var waiting: [Pending]
            var cancels: [@Sendable () -> Void]
        }
        let taken = lock.withLock { () -> Taken in
            generation += 1
            wanted = false
            running = false
            noMedia = false
            helloAt = nil
            model = MediaBridgeModel(tokensAfter: model.lastToken, framesAfter: model.lastFrame)
            policy.reset()
            let taken = Taken(
                attempt: attempt, pipe: pipe, waiting: Array(commands.values),
                cancels: [cancelHold, cancelWake].compactMap { $0 })
            attempt = nil
            pipe = nil
            commands = [:]
            cancelHold = nil
            cancelWake = nil
            return taken
        }
        for cancel in taken.cancels { cancel() }
        taken.pipe?.close()
        taken.attempt?.cancel()
        for pending in taken.waiting {
            pending.cancelTimeout()
            pending.continuation.resume(returning: .failed)
        }
    }

    // MARK: Starting a stream

    /// Starts the tool when the host wants it and may (lock held).
    private func startIfAllowed() {
        guard wanted, !running, policy.mayStart(at: timers.now()) else { return }
        // The effect: a task cancelled by now belongs to a run that ended.
        guard !Task.isCancelled else { return }
        generation += 1
        started += 1
        running = true
        let mine = generation
        let attempt = link.makeAttempt()
        self.attempt = attempt
        let thread = Thread { [self] in pump(attempt, generation: mine) }
        thread.name = "andarium-media-bridge"
        thread.qualityOfService = .utility
        thread.start()
    }

    /// The stream's thread: runs the attempt, feeds what the tool writes
    /// through the decoder, and says how it ended.
    private func pump(_ attempt: any MediaBridgeAttempt, generation mine: Int) {
        var end = End.closed
        var decoder = MediaBridgeDecoder(requestedVersion: MediaBridgeProtocol.version)
        // HELLO is owed within its time of this moment, which is before the
        // connection is made.
        let began = timers.now()
        // The guest's time at which the last bytes were taken: a frame's idle
        // limit runs from there, not from whenever the next read begins.
        var lastArrival = began
        // The guest's time at which the loop ended, which is when the stream did:
        // winding the attempt down after it (closing a shell waits for a peer that
        // may not be reading) is not part of how long the stream ran.
        var endedAt: Double?
        do {
            try attempt.run(version: MediaBridgeProtocol.version, helloWithin: limits.helloWithin) { pipe in
                let adopted = lock.withLock { () -> Bool in
                    guard generation == mine else { return false }
                    self.pipe = pipe
                    return true
                }
                guard adopted else {
                    pipe.close()
                    return
                }
                // Left by a throw (the connection broke), the loop ended when it was seen; at the
                // end of the tool's output it ended when that was received.
                defer { if endedAt == nil { endedAt = timers.now() } }
                while true {
                    let before = timers.now()
                    let deadline = readDeadline(decoder, began: began, lastArrival: lastArrival)
                    var limit: Duration?
                    if let deadline {
                        guard deadline > before else { throw MediaBridgeViolation.stalled }
                        limit = .milliseconds(Int64(((deadline - before) * 1000).rounded(.up)))
                    }
                    let read: MediaBridgeChunk
                    do {
                        read = try pipe.read(limit: limit, stamp: { timers.now() })
                    } catch MediaBridgePipeError.timedOut {
                        // The tool did not finish what it began, or did not begin.
                        throw MediaBridgeViolation.stalled
                    } catch let violation as MediaBridgeViolation {
                        throw violation
                    } catch {
                        // The connection to the guest ended inside a frame: the same
                        // as the tool ending its output there, a frame that did not
                        // complete and not a stream that ended.
                        if decoder.isMidFrame { throw MediaBridgeViolation.stalled }
                        throw error
                    }
                    // What the stream did is dated by the message that carried it, which the pipe
                    // stamped when it took it, and not by when this thread got to it.
                    let arrived = read.receivedAt
                    guard let chunk = read.data else {
                        endedAt = arrived
                        // The tool ended its output inside a frame: that is a frame
                        // that did not complete, not a tool that finished.
                        if decoder.isMidFrame { throw MediaBridgeViolation.stalled }
                        // ... and one that ended after HELLO was due, with none said, did not
                        // say it in time, whether or not the watchdog's tick came first.
                        if !decoder.sawHello, arrived > began + limits.helloWithin {
                            throw MediaBridgeViolation.stalled
                        }
                        return
                    }
                    // Bytes that come after the deadline are late, whatever they
                    // complete: the watchdog looks only every so often.
                    if let deadline, arrived > deadline { throw MediaBridgeViolation.stalled }
                    lastArrival = arrived
                    // What the tool said before it broke the protocol is delivered first: a
                    // valid answer is its caller's whether or not an error follows it in the
                    // same message, and the stream still ends in the violation.
                    let fed = decoder.feedKeepingEvents(chunk, at: arrived)
                    guard handle(fed.events, receivedAt: arrived, generation: mine) else { return }
                    if let violation = fed.violation { throw violation }
                }
            }
        } catch let violation as MediaBridgeViolation {
            end = .violation(violation)
        } catch {
            end = .failed
        }
        finish(generation: mine, end: end, endedAt: endedAt)
    }

    /// The time (on the guest's clock) by which the next bytes are owed, or nil
    /// when the tool may be silent for as long as it likes: HELLO is owed
    /// within `helloWithin` of the start, and a frame that has begun within
    /// `frameIdle` of the bytes taken last and `frameTotal` of its first. Both
    /// are fixed by what arrived and when, whenever the next read is made.
    private func readDeadline(_ decoder: MediaBridgeDecoder, began: Double, lastArrival: Double) -> Double? {
        var deadline: Double?
        if !decoder.sawHello { deadline = began + limits.helloWithin }
        if decoder.isMidFrame, let started = decoder.frameStartedAt {
            let frame = min(lastArrival + limits.frameIdle, started + limits.frameTotal)
            deadline = min(deadline ?? frame, frame)
        }
        return deadline
    }

    /// Takes the frames of a chunk, which was received at `receivedAt`; false
    /// when the stream is no longer the client's.
    private func handle(_ events: [MediaBridgeEvent], receivedAt: Double, generation mine: Int) -> Bool {
        let now = timers.now()
        var changed = false
        var hold: Double?
        var answered: [(Pending, MediaSendResult)] = []
        let current = lock.withLock { () -> Bool in
            guard generation == mine else { return false }
            for event in events {
                switch event {
                case .hello:
                    helloAt = receivedAt
                case .result(let result):
                    // An answer to an id the host allocated and has not written is
                    // the tool's invention, and ends nothing.
                    if commands[result.commandID]?.written == true,
                       let pending = commands.removeValue(forKey: result.commandID) {
                        answered.append((pending, Self.sendResult(result.status)))
                    }
                default:
                    switch model.receive(event, at: now) {
                    case .changed:
                        changed = true
                        noMedia = false
                    case .hold(let until):
                        hold = until
                    case .none:
                        break
                    }
                }
            }
            if let until = hold {
                cancelHold?()
                cancelHold = timers.schedule(after: max(until - now, 0)) { [weak self] in
                    self?.release(generation: mine)
                }
            }
            return true
        }
        for (pending, result) in answered {
            pending.cancelTimeout()
            pending.continuation.resume(returning: result)
        }
        if changed { notify(for: mine) }
        return current
    }

    /// A NOW the host held back is due.
    private func release(generation mine: Int) {
        let now = timers.now()
        let action = lock.withLock { () -> MediaBridgeModel.Action in
            guard generation == mine else { return .none }
            let action = model.release(at: now)
            switch action {
            case .changed: noMedia = false
            case .hold(let until):
                cancelHold = timers.schedule(after: max(until - now, 0)) { [weak self] in
                    self?.release(generation: mine)
                }
            case .none: break
            }
            return action
        }
        if action == .changed { notify(for: mine) }
    }

    /// The stream ended: what it said goes, the commands that waited for it
    /// fail, and the restart policy decides when the next one may start.
    private func finish(generation mine: Int, end: End, endedAt: Double?) {
        let now = timers.now()
        let ended = endedAt ?? now
        var waiting: [Pending] = []
        let current = lock.withLock { () -> Bool in
            guard generation == mine else { return false }
            running = false
            attempt = nil
            pipe = nil
            let ran = helloAt.map { ended - $0 }
            helloAt = nil
            var violated = false
            if case .violation(let why) = end {
                violated = true
                lastViolation = why
            }
            policy.ended(at: ended, ran: ran, violated: violated)
            model = MediaBridgeModel(tokensAfter: model.lastToken, framesAfter: model.lastFrame)
            cancelHold?()
            cancelHold = nil
            waiting = Array(commands.values)
            commands = [:]
            // A stream that failed (it broke the protocol, said nothing, or ran
            // for less than a healthy run) leaves no media shown: a tool that
            // exits at once, however often it is started, is no media. A
            // healthy run that ended (a guest suspend) leaves what was known.
            noMedia = violated || policy.failures > 0
            // The observer reads again when the wait is over, and that read
            // starts the next stream. The wake is armed in the scope that
            // ended the stream: a `reset` after it cancels the wake, and one
            // before it never gets here.
            if wanted, !policy.givenUp {
                cancelWake?()
                let wait = policy.wait(at: now)
                cancelWake = timers.schedule(after: wait) { [weak self] in self?.notify(for: mine) }
            }
            return true
        }
        guard current else { return }
        for pending in waiting {
            pending.cancelTimeout()
            pending.continuation.resume(returning: .failed)
        }
        notify(for: mine)
    }

    /// Tells the observer, if the stream `mine` is still the client's: the
    /// check and the call are one step under the lock, so that a reset cannot
    /// come between them and have the notice of the run it ended counted in the
    /// next. The observer is therefore called with the lock held: it must be
    /// quick and must not call back into the client (`observe`).
    private func notify(for mine: Int) {
        lock.withLock {
            guard generation == mine else { return }
            changeHandler?()
        }
    }

    private func complete(_ id: UInt32, _ result: MediaSendResult) {
        let pending = lock.withLock { commands.removeValue(forKey: id) }
        pending?.cancelTimeout()
        pending?.continuation.resume(returning: result)
    }

    private static func sendResult(_ status: MediaBridgeResult.Status) -> MediaSendResult {
        switch status {
        case .sent: .sent
        case .noSuchSession: .noSuchSession
        case .notSupported: .notSupported
        case .failed: .failed
        }
    }
}
