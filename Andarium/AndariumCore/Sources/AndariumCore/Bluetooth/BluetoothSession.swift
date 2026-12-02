// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Dispatch
import Foundation

/// A one-shot timer on the session's queue. The session arms one for the earliest deadline of everything it owns.
protocol BluetoothSessionTimer: AnyObject {
    /// Called on the session's queue when the armed time has passed.
    var fired: (() -> Void)? { get set }
    /// Arms the timer for `deadline` (a time of the session's clock), or disarms it.
    func arm(at deadline: UInt64?)
    func cancel()
}

/// The timer of a run: a dispatch timer that is armed for a time and never repeats.
final class BluetoothSessionLiveTimer: BluetoothSessionTimer {
    var fired: (() -> Void)?
    private let source: DispatchSourceTimer
    private let clock: () -> UInt64
    private var cancelled = false

    init(queue: DispatchQueue, clock: @escaping () -> UInt64) {
        self.clock = clock
        source = DispatchSource.makeTimerSource(queue: queue)
        source.schedule(deadline: .distantFuture, repeating: .never, leeway: .milliseconds(5))
        source.setEventHandler { [weak self] in self?.fired?() }
        source.resume()
    }

    func arm(at deadline: UInt64?) {
        guard !cancelled else { return }
        guard let deadline else { return source.schedule(deadline: .distantFuture, repeating: .never, leeway: .milliseconds(5)) }
        let now = clock()
        let delay = deadline > now ? min(deadline - now, UInt64(Int64.max / 2)) : 0
        source.schedule(deadline: .now() + .nanoseconds(Int(delay)), repeating: .never, leeway: .milliseconds(5))
    }

    func cancel() {
        guard !cancelled else { return }
        cancelled = true
        fired = nil
        source.cancel()
    }
}

/// What the session makes of a run's Bluetooth, for the bug report: the run's totals, and the counters of the boot
/// that is running (or ran last).
public struct BluetoothSessionSnapshot: Equatable, Sendable {
    /// The number of the boot in the run (1 at the first), 0 before the run began a boot.
    public var boot = 0
    public var active = false
    public var streamOpen = false
    /// Over the run, with every boot.
    public var streamsOpened = 0
    public var connectAttempts = 0
    public var connectAttemptsFailed = 0
    public var violationCloses: [BluetoothViolation: Int] = [:]
    /// The attempts of this boot ended (no listener 60 s after the boot completed), and the reconnects of the run
    /// ended (the third violation close).
    public var gaveUp = false
    public var reconnectsStopped = false
    /// Times the timer found its next deadline already past after many firings at one time.
    public var timerSpins = 0
    /// iOS's power as the radio reports it and the power the bridge was told, and whether the gate ended the links.
    public var iosPower = RadioPower.unknown
    public var gatePower = RadioPower.unknown
    public var linksEnded = false
    public var linkCount = 0
    public var peerCount = 0
    /// The controller's and the bridge's own accounting of what they hold.
    public var memoryUse = 0
    public var controller = BluetoothCounters()
    public var bridge = BluetoothBridgeCounters()
    public var gate = BluetoothGateCounters()
    public var radio = RadioStatistics()

    public init() {}
}

/// The owner of Bluetooth for one run of the guest: the controller, the radio gate, the bridge and the radio, the
/// stream to the guest's HAL, and the attempts to reach it. All of it runs on one serial queue; every call returns
/// at once.
///
/// **No bit, no Bluetooth.** `update(enabled:running:booted:foreground:)` takes the run's host-feature bit. Without it
/// (or with the guest not running normally) nothing is made: no attempt to reach the guest, no radio, no manager.
///
/// **One boot at a time.** A run with the bit makes a controller, a gate, a bridge and a radio, and again after
/// `guestRestarted()`; each is released at the end of its boot (the radio stops its scan, ends every connection it
/// made, and drops its delegate and its manager). The controller's address and salt are the run's, the same in every
/// boot.
///
/// **Reaching the HAL.** From the start of a boot the session opens the stream (`GuestStreamOpener`, which bounds
/// each attempt) every 250 ms until one opens or 60 s after the boot completed, when it logs once and leaves the boot
/// without Bluetooth. A stream that ends is opened again after `HciController.reconnectDelay` (0.5, 1, 2, 4, 8
/// seconds for streams that did not last): at the same pace for a minute, and every 8 seconds after it. The third
/// stream the controller closed for a violation ends the attempts for the run. A stream never waits for the radio.
///
/// **In front.** The gate keeps the rules of being away (`BluetoothRadioGate`); the session tells it where the
/// application is.
///
/// Logs carry counters, opcode numbers and violation classes, never an address, key, name, UUID, value or advertising
/// byte.
public final class BluetoothSession: @unchecked Sendable {
    public typealias Log = @Sendable (String) -> Void
    public typealias Attempt = @Sendable (@escaping @Sendable (Int32?) -> Void) -> Void

    /// Time as the controller, the bridge, the gate and the radio count it: monotonic, and counting while the
    /// device sleeps.
    public static let monotonicNanoseconds: @Sendable () -> UInt64 = { clock_gettime_nsec_np(CLOCK_MONOTONIC) }

    /// Fires this many times at one time before the session defers the next firing by a millisecond: a deadline
    /// that stays past is a fault, and it must not spin.
    static let spinLimit = 1000

    let queue: DispatchQueue
    private let identity: ControllerIdentity
    private let clock: () -> UInt64
    private let log: Log
    private let makeRadio: @Sendable () -> any BluetoothSessionRadio
    private let timer: BluetoothSessionTimer
    private let attempt: Attempt
    private let publish: @Sendable (BluetoothSessionSnapshot) -> Void
    /// The most sends one flush makes, and the most bytes of one (a flush that leaves output behind arms the write
    /// source).
    private let flushRounds: Int
    private let flushChunk: Int
    /// Withdraws the attempt that waits behind an open that is out: a boot that ended has no use for it.
    private let cancelAttempts: @Sendable () -> Void

    /// The latest foreground state the owner submitted, which the gate acts on from the queue before the block that
    /// carries a state runs (a block queued behind others can run long after a later call replaced it).
    private let submittedFront = SubmittedFront()

    // Touched only on `queue`.
    private var enabled = false
    private var running = false
    private var booted = false
    private var foreground = false
    /// When the application last changed between front and away, as the owner read the clock at the call; and the
    /// latest such time of any call (the calls are ordered, their readings may not be).
    private var foregroundSince: UInt64 = 0
    private var lastCallAt: UInt64 = 0
    private var foregroundKnown = false
    private var runActive = false
    private var boot: Boot?
    private var bootNumber = 0
    private var attemptCount: UInt64 = 0
    private var totals = BluetoothSessionSnapshot()
    /// What the boot that ended last counted (its counters outlive it until the next boot's replace them), and what
    /// the run learned about Core Bluetooth in any boot.
    private var lastBoot: BootFacts?
    private var runFacts = RadioFacts()
    private var armedFor: UInt64?
    private var lastFire: UInt64 = 0
    private var firesAtLastTime = 0
    private var inEntry = false
    private var entryAgain = false
    private var lastPublish: UInt64?
    private var publishDirty = false
    private var publishDue: UInt64?

    public convenience init(
        opener: any GuestStreamOpener, identity: ControllerIdentity, queue: DispatchQueue,
        clock: @escaping @Sendable () -> UInt64 = BluetoothSession.monotonicNanoseconds, log: @escaping Log,
        makeRadio: @escaping @Sendable () -> any BluetoothSessionRadio,
        snapshots: @escaping @Sendable (BluetoothSessionSnapshot) -> Void
    ) {
        let utility = DispatchQueue(label: "andarium-bluetooth-connect", qos: .utility)
        // One open at a time, whatever the restarts ask: an attempt a later one superseded queues nothing behind it.
        let single = SingleFlightOpener(post: { utility.async(execute: $0) }, open: { try? opener.openStream() })
        self.init(
            identity: identity, queue: queue, clock: clock, log: log, makeRadio: makeRadio,
            timer: BluetoothSessionLiveTimer(queue: queue, clock: clock),
            attempt: { completion in single.request(completion) }, snapshots: snapshots,
            cancelAttempts: { single.withdrawWaiting() })
    }

    init(
        identity: ControllerIdentity, queue: DispatchQueue, clock: @escaping @Sendable () -> UInt64, log: @escaping Log,
        makeRadio: @escaping @Sendable () -> any BluetoothSessionRadio, timer: BluetoothSessionTimer,
        attempt: @escaping Attempt, snapshots: @escaping @Sendable (BluetoothSessionSnapshot) -> Void,
        flushRounds: Int = 256, flushChunk: Int = 16 * 1024, cancelAttempts: @escaping @Sendable () -> Void = {}
    ) {
        self.cancelAttempts = cancelAttempts
        self.flushRounds = flushRounds
        self.flushChunk = flushChunk
        self.identity = identity
        self.queue = queue
        self.clock = clock
        self.log = log
        self.makeRadio = makeRadio
        self.timer = timer
        self.attempt = attempt
        self.publish = snapshots
        timer.fired = { [weak self] in self?.timerFired() }
    }

    deinit {
        timer.cancel()
        // The owner ends a run with `update`; a session dropped before then still lets go of what it holds.
        cancelAttempts()
        if let boot {
            queue.async { boot.teardown() }
        }
    }

    // MARK: The owner's calls

    /// What is wanted now. `enabled` is the run's host-feature bit (fixed at the start), `running` a normal run of the
    /// guest, `booted` that Android reported boot completed in it, `foreground` that the application is in front.
    public func update(enabled: Bool, running: Bool, booted: Bool, foreground: Bool) {
        // The time of the call is the time of the edge: the block below can run long after it, when the application
        // was suspended right after leaving the front.
        let submitted = clock()
        submittedFront.set(foreground)
        queue.async { [self] in
            self.enabled = enabled
            self.running = running
            self.booted = booted
            let time = max(submitted, lastCallAt)
            lastCallAt = time
            if !foregroundKnown || foreground != self.foreground { foregroundSince = time }
            foregroundKnown = true
            self.foreground = foreground
            if enabled && running {
                if !runActive { beginRun() }
                if boot == nil { beginBoot(bootedAt: time) }
                if let boot {
                    // Boot completed is dated at the call that said it, as the front edges are.
                    markBooted(boot, at: time)
                    boot.gate.update(front: foreground, at: time)
                }
            } else if runActive {
                endRun()
            }
            afterEntry()
        }
    }

    /// The guest restarted itself: what was connected to is gone, and the next boot begins the attempts again.
    public func guestRestarted() {
        queue.async { [self] in
            booted = false
            if let boot { endBoot(boot) }
            if runActive { beginBoot() }
            afterEntry()
        }
    }

    /// Returns when everything asked of the session so far, and what that posted, has been done.
    public func settle() {
        queue.sync {}
        queue.sync {}
    }

    // MARK: A run

    private func beginRun() {
        runActive = true
        bootNumber = 0
        totals = BluetoothSessionSnapshot()
        totals.active = true
        lastBoot = nil
        runFacts = RadioFacts()
        lastPublish = nil
        publishDirty = true
    }

    private func endRun() {
        if let boot { endBoot(boot) }
        runActive = false
        totals.active = false
        publishSnapshot(force: true)
        timer.arm(at: nil)
        armedFor = nil
    }

    /// The third stream the controller closed for a violation ends the attempts for the run; a boot still begins (its
    /// radio and its counters are its own) and only the reopening of the stream is refused.
    private var attemptsAllowed: Bool {
        totals.violationCloses.values.reduce(0, +) < BluetoothLimits.violationClosesPerRun
    }

    // MARK: A boot

    private final class Boot: @unchecked Sendable {
        let number: Int
        let radio: any BluetoothSessionRadio
        let gate: BluetoothRadioGate
        let bridge: BluetoothBridge
        let controller: HciController
        var stream: BluetoothSessionStream?
        /// Why the stream must end, set from inside a call of the controller or of the stream, and acted on when
        /// the outermost entry returns.
        var endRequest: EndCause?
        var attemptInFlight = false
        /// The serial of the attempt in flight (the session's own count), so a late answer of an older one is ignored.
        var attemptSerial: UInt64 = 0
        var attemptStartedAt: UInt64 = 0
        /// When the next attempt is due, or nil: none (an open stream, or the attempts ended).
        var nextAttemptAt: UInt64?
        /// Before any stream opened in this boot: the attempts end 60 s after the boot completed.
        var firstRound = true
        var roundStartedAt: UInt64
        var bootedAt: UInt64?
        var giveUpAt: UInt64?
        var gaveUp = false
        var released = false

        init(
            number: Int, radio: any BluetoothSessionRadio, gate: BluetoothRadioGate, bridge: BluetoothBridge,
            controller: HciController, now: UInt64
        ) {
            self.number = number
            self.radio = radio
            self.gate = gate
            self.bridge = bridge
            self.controller = controller
            roundStartedAt = now
            nextAttemptAt = now
        }

        /// Lets go of everything the boot holds, once: the stream, then the radio.
        func teardown() {
            if let stream {
                self.stream = nil
                stream.close()
                controller.streamClosed()
                bridge.streamChanged()
            }
            attemptSerial = 0
            guard !released else { return }
            released = true
            radio.activity = nil
            controller.onClose = nil
            radio.releaseRadio()
            radio.events = nil
            gate.detach()
            bridge.events = nil
        }
    }

    private enum EndCause {
        case violation(BluetoothViolation)
        case guestClosed
        case failed(Int32)
    }

    private func beginBoot(bootedAt time: UInt64? = nil) {
        bootNumber += 1
        let now = clock()
        let radio = makeRadio()
        let submitted = submittedFront
        let gate = BluetoothRadioGate(radio: radio, clock: clock, whileFront: { submitted.whileFront($0) })
        let bridgeBox = WeakBoot()
        let bridge = BluetoothBridge(
            radio: gate, salt: identity.salt, clock: clock,
            post: { [weak self, bridgeBox] work in
                guard let session = self else { return }
                let posted = PostedWork(work)
                session.queue.async { [weak session, bridgeBox] in
                    guard let session, let boot = bridgeBox.boot, session.boot === boot else { return }
                    posted.run()
                    session.afterEntry()
                }
            })
        let controller = HciController(address: identity.address, link: bridge, clock: clock, log: log)
        let boot = Boot(number: bootNumber, radio: radio, gate: gate, bridge: bridge, controller: controller, now: now)
        bridgeBox.boot = boot
        bridge.events = controller
        gate.attach(bridge)
        radio.events = gate
        controller.onClose = { [weak boot] reason in boot?.endRequest = .violation(reason) }
        radio.activity = { [weak self, weak boot] in
            guard let self, let boot, self.boot === boot else { return }
            self.afterEntry()
        }
        if !attemptsAllowed { boot.nextAttemptAt = nil }
        self.boot = boot
        totals.boot = bootNumber
        publishDirty = true
        if !foreground { gate.update(front: false, at: foregroundSince) }
        markBooted(boot, at: time)
        startAttemptIfDue(boot)
    }

    /// Work the bridge posts, run on the session's queue (where the bridge is used).
    private struct PostedWork: @unchecked Sendable {
        let run: () -> Void
        init(_ run: @escaping () -> Void) { self.run = run }
    }

    /// Posted work finds its boot through this, so the bridge does not hold the boot that holds it.
    private final class WeakBoot: @unchecked Sendable {
        weak var boot: Boot?
    }

    /// A value the owner's thread sets and the session's queue acts on: a call made while the latest state is in front
    /// holds the next `set` until it returns, so the owner's leave lands before the check or after the call. The lock
    /// is recursive (a radio that answers from inside a call reaches the gate again on the same thread).
    private final class SubmittedFront: @unchecked Sendable {
        private let lock = NSRecursiveLock()
        private var front = true

        func set(_ value: Bool) { lock.withLock { front = value } }

        func whileFront(_ call: () -> Void) -> Bool {
            lock.lock()
            defer { lock.unlock() }
            guard front else { return false }
            call()
            return true
        }
    }

    private func endBoot(_ boot: Boot) {
        // The counters of the boot are the run's last word on it (the terminal snapshot is made after the boot is gone).
        var facts = BootFacts(boot)
        facts.linkCount = 0
        facts.peerCount = 0
        facts.memoryUse = 0
        lastBoot = facts
        learn(boot.radio.statistics.facts)
        boot.teardown()
        // The boot's attempt that waits behind an open is not made: its answer would find the boot gone.
        cancelAttempts()
        if self.boot === boot { self.boot = nil }
        totals.streamOpen = false
        publishDirty = true
    }

    /// `time` is when the call that said boot completed was made (a block queued behind others runs long after it);
    /// the window to reach the guest's HAL counts from it.
    private func markBooted(_ boot: Boot, at time: UInt64? = nil) {
        guard booted, boot.bootedAt == nil else { return }
        let now = time ?? clock()
        boot.bootedAt = now
        if boot.firstRound, boot.stream == nil, boot.nextAttemptAt != nil {
            boot.giveUpAt = now &+ BluetoothLimits.connectGiveUp
        }
    }

    // MARK: Reaching the guest's HAL

    private func startAttemptIfDue(_ boot: Boot) {
        guard boot.stream == nil, !boot.gaveUp else { return }
        let now = clock()
        // The time to give up is the boot's, whether or not an attempt is out: its answer after it is not used.
        if let giveUpAt = boot.giveUpAt, now >= giveUpAt { return giveUp(boot) }
        guard let due = boot.nextAttemptAt, !boot.attemptInFlight, now >= due else { return }
        boot.attemptInFlight = true
        boot.attemptStartedAt = now
        attemptCount &+= 1
        let serial = attemptCount
        boot.attemptSerial = serial
        totals.connectAttempts += 1
        attempt { [weak self] descriptor in
            guard let self else {
                if let descriptor { Darwin.close(descriptor) }
                return
            }
            self.queue.async { self.attemptFinished(serial, descriptor) }
        }
    }

    private func attemptFinished(_ serial: UInt64, _ descriptor: Int32?) {
        guard let boot, boot.attemptSerial == serial, boot.attemptInFlight, !boot.released else {
            if let descriptor { Darwin.close(descriptor) }
            return
        }
        boot.attemptInFlight = false
        let now = clock()
        // An open that succeeds after the time to give up is closed and not used.
        if let giveUpAt = boot.giveUpAt, now >= giveUpAt {
            if let descriptor { Darwin.close(descriptor) }
            giveUp(boot)
            afterEntry()
            return
        }
        if let descriptor, boot.stream == nil, openStream(boot, descriptor) {
            afterEntry()
            return
        }
        totals.connectAttemptsFailed += 1
        boot.nextAttemptAt = max(now, boot.attemptStartedAt &+ attemptInterval(boot, now: now))
        afterEntry()
    }

    /// 250 ms; in a round that follows a lost stream, every 8 seconds once a minute of it has passed.
    private func attemptInterval(_ boot: Boot, now: UInt64) -> UInt64 {
        if !boot.firstRound, now &- boot.roundStartedAt >= BluetoothLimits.connectGiveUp {
            return UInt64(BluetoothLimits.reconnectDelays[BluetoothLimits.reconnectDelays.count - 1] * 1e9)
        }
        return BluetoothLimits.connectAttemptInterval
    }

    private func giveUp(_ boot: Boot) {
        guard !boot.gaveUp else { return }
        boot.gaveUp = true
        boot.nextAttemptAt = nil
        boot.giveUpAt = nil
        // The attempt that is out (if any) has run out of time: its answer, when it comes, is closed unused.
        boot.attemptSerial = 0
        boot.attemptInFlight = false
        totals.gaveUp = true
        log("bluetooth: no listener in the guest 60 s after boot completed, not trying again in this boot")
    }

    /// The descriptor the attempt returned becomes the stream. False (the descriptor closed) if it cannot be used.
    private func openStream(_ boot: Boot, _ descriptor: Int32) -> Bool {
        let stream = BluetoothSessionStream(
            descriptor: descriptor, queue: queue,
            onReadable: { [weak self, weak boot] in
                guard let self, let boot, self.boot === boot else { return }
                self.readable(boot)
            },
            onWritable: { [weak self, weak boot] in
                guard let self, let boot, self.boot === boot else { return }
                self.afterEntry()
            })
        guard let stream else {
            Darwin.close(descriptor)
            return false
        }
        boot.stream = stream
        boot.firstRound = false
        boot.giveUpAt = nil
        boot.nextAttemptAt = nil
        boot.endRequest = nil
        totals.streamsOpened += 1
        totals.streamOpen = true
        publishDirty = true
        boot.controller.streamOpened()
        boot.bridge.streamChanged()
        return true
    }

    private func readable(_ boot: Boot) {
        guard let stream = boot.stream, boot.endRequest == nil else { return }
        switch stream.read() {
        case .bytes(let bytes): boot.controller.receive(bytes)
        case .wouldBlock: break
        case .endOfStream: boot.endRequest = .guestClosed
        case .failed(let code): boot.endRequest = .failed(code)
        }
        afterEntry()
    }

    /// Closes the stream, tells the controller and the bridge, and plans the next attempt.
    private func endStream(_ boot: Boot, _ cause: EndCause) {
        guard let stream = boot.stream else { return }
        boot.stream = nil
        stream.close()
        totals.streamOpen = false
        publishDirty = true
        switch cause {
        case .violation(let reason):
            totals.violationCloses[reason, default: 0] += 1
        case .guestClosed:
            log("bluetooth: stream ended by the guest")
        case .failed(let code):
            log("bluetooth: stream failed, errno \(code)")
        }
        boot.controller.streamClosed()
        boot.bridge.streamChanged()
        let closes = totals.violationCloses.values.reduce(0, +)
        guard boot.controller.reconnectAllowed, closes < BluetoothLimits.violationClosesPerRun else {
            boot.nextAttemptAt = nil
            if !totals.reconnectsStopped { log("bluetooth: no more connections to the guest in this run") }
            totals.reconnectsStopped = true
            return
        }
        let now = clock()
        let due = now &+ UInt64(boot.controller.reconnectDelay * 1e9)
        boot.nextAttemptAt = due
        boot.roundStartedAt = due
        boot.giveUpAt = nil
    }

    // MARK: Entries

    /// Every entry (bytes, a timer, posted work, a radio event) ends here: a stream that must end ends, the
    /// controller's output goes to the guest, the timer is set for the next deadline, and the snapshot goes out when
    /// it is due.
    private func afterEntry(changed: Bool = true) {
        if inEntry {
            entryAgain = true
            return
        }
        inEntry = true
        defer { inEntry = false }
        repeat {
            entryAgain = false
            guard let boot, !boot.released else { break }
            for _ in 0..<4 {
                if let cause = boot.endRequest {
                    boot.endRequest = nil
                    endStream(boot, cause)
                    break
                }
                flush(boot)
                if boot.endRequest == nil { break }
            }
        } while entryAgain
        if changed { publishDirty = true }
        publishSnapshot(force: false)
        reschedule()
    }

    private func flush(_ boot: Boot) {
        guard let stream = boot.stream else { return }
        var rounds = 0
        while boot.controller.outputByteCount > 0, rounds < flushRounds {
            rounds += 1
            if stream.waitingToWrite { return }
            let bytes = boot.controller.peekOutput(maxBytes: flushChunk)
            switch stream.send(bytes) {
            case .sent(let count): boot.controller.consumeOutput(count)
            case .wouldBlock:
                stream.waitToWrite()
                return
            case .failed(let code):
                boot.endRequest = .failed(code)
                return
            }
            if boot.endRequest != nil { return }
        }
        // Sends that were all partial leave output behind: nothing else would flush it before the next entry, so the
        // write source is armed and calls back when the socket takes more.
        if boot.controller.outputByteCount > 0, boot.endRequest == nil, !stream.waitingToWrite { stream.waitToWrite() }
    }

    private func timerFired() {
        let now = clock()
        armedFor = nil
        if now == lastFire { firesAtLastTime += 1 } else { firesAtLastTime = 0 }
        lastFire = now
        // A firing that only publishes the snapshot is not activity, or the snapshot would keep the timer running.
        var worked = true
        if let boot, !boot.released {
            worked = (workDeadlines(boot).min() ?? .max) <= now
            boot.radio.tick()
            boot.gate.tick()
            boot.controller.tick()
            boot.bridge.tick()
            startAttemptIfDue(boot)
        }
        if let due = publishDue, now >= due { publishSnapshot(force: true) }
        afterEntry(changed: worked)
    }

    /// The deadlines of what the boot owns: the layers' own, and the attempts'.
    private func workDeadlines(_ boot: Boot) -> [UInt64] {
        var due: [UInt64] = [
            boot.controller.nextDeadline, boot.bridge.nextDeadline, boot.gate.nextDeadline, boot.radio.nextDeadline,
        ].compactMap { $0 }
        if boot.stream == nil {
            if !boot.attemptInFlight, let next = boot.nextAttemptAt { due.append(next) }
            if let giveUpAt = boot.giveUpAt { due.append(giveUpAt) }
        }
        return due
    }

    private func reschedule() {
        guard let boot, !boot.released else {
            if armedFor != nil { armedFor = nil; timer.arm(at: nil) }
            return
        }
        var due = workDeadlines(boot)
        if let publishDue { due.append(publishDue) }
        guard var next = due.min() else {
            if armedFor != nil { armedFor = nil; timer.arm(at: nil) }
            return
        }
        // A deadline that is past, again and again at one time, is a fault: it must not spin.
        if next <= lastFire, firesAtLastTime >= Self.spinLimit {
            totals.timerSpins += 1
            next = lastFire &+ BluetoothLimits.nanosecondsPerMillisecond
            firesAtLastTime = 0
        }
        guard next != armedFor else { return }
        armedFor = next
        timer.arm(at: next)
    }

    // MARK: The snapshot

    private func publishSnapshot(force: Bool) {
        guard force || publishDirty else { return }
        let now = clock()
        if !force, let last = lastPublish, now &- last < BluetoothLimits.nanosecondsPerSecond {
            publishDue = last &+ BluetoothLimits.nanosecondsPerSecond
            return
        }
        publishDue = nil
        publishDirty = false
        lastPublish = now
        publish(makeSnapshot())
    }

    /// The snapshot as it is now (for the tests: the owner reads what `snapshots` pushed).
    func currentSnapshot() -> BluetoothSessionSnapshot { makeSnapshot() }

    /// What a boot counts and holds, as the snapshot shows it.
    private struct BootFacts {
        var number: Int
        var gaveUp: Bool
        var iosPower: RadioPower
        var gatePower: RadioPower
        var linksEnded: Bool
        var linkCount: Int
        var peerCount: Int
        var memoryUse: Int
        var controller: BluetoothCounters
        var bridge: BluetoothBridgeCounters
        var gate: BluetoothGateCounters
        var radio: RadioStatistics

        init(_ boot: Boot) {
            number = boot.number
            gaveUp = boot.gaveUp
            iosPower = boot.gate.iosPower
            gatePower = boot.gate.reportedPower
            linksEnded = boot.gate.ended
            linkCount = boot.bridge.linkCount
            peerCount = boot.bridge.peerCount
            memoryUse = boot.controller.memoryUse + boot.bridge.memoryUse
            controller = boot.controller.counters
            bridge = boot.bridge.counters
            gate = boot.gate.counters
            radio = boot.radio.statistics
        }
    }

    /// The run's facts about Core Bluetooth: that a manager was made in a boot of it, and what the authorization said
    /// then (the first time), however many boots came after.
    private func learn(_ facts: RadioFacts) {
        guard facts.managerCreated, !runFacts.managerCreated else { return }
        runFacts.managerCreated = true
        runFacts.authorizationAtCreation = facts.authorizationAtCreation
    }

    private func makeSnapshot() -> BluetoothSessionSnapshot {
        var snapshot = totals
        snapshot.active = runActive
        var facts = lastBoot
        if let boot {
            facts = BootFacts(boot)
            learn(facts?.radio.facts ?? RadioFacts())
        }
        if let facts {
            snapshot.boot = facts.number
            snapshot.gaveUp = facts.gaveUp
            snapshot.iosPower = facts.iosPower
            snapshot.gatePower = facts.gatePower
            snapshot.linksEnded = facts.linksEnded
            snapshot.linkCount = facts.linkCount
            snapshot.peerCount = facts.peerCount
            snapshot.memoryUse = facts.memoryUse
            snapshot.controller = facts.controller
            snapshot.bridge = facts.bridge
            snapshot.gate = facts.gate
            snapshot.radio = facts.radio
        }
        if runFacts.managerCreated, !snapshot.radio.facts.managerCreated {
            snapshot.radio.facts.managerCreated = true
            snapshot.radio.facts.authorizationAtCreation = runFacts.authorizationAtCreation
        }
        return snapshot
    }
}
