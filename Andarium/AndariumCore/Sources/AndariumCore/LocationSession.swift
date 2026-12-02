// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The device's position source as a session drives it: the application reads
/// iOS's Core Location while it runs, and hands each reading to the stream the
/// session gave it.
@MainActor
public protocol LocationUpdates: AnyObject {
    /// Starts reading positions for `stream`. A stream the source has not
    /// started gets a new location manager of its own; the stream it has
    /// started already resumes its manager. Whatever it reads, and whatever
    /// it fails to, goes to `stream` and to no other.
    func start(_ stream: LocationStream)
    /// Stops reading. The stream's manager stays, paused.
    func stop()
    /// The current stream is over: its manager stops and is dropped with its
    /// delegate, and nothing it still had on its way arrives.
    func discard()
}

/// Why the system cannot read positions, as the session needs it.
public enum LocationFailure: Equatable, Sendable {
    /// The system refused: the access is not there. Reading ends until the
    /// access changes.
    case denied
    /// The system cannot place the device now (no signal, no network) and
    /// keeps trying. Reading goes on.
    case unavailable
}

/// The guest's GNSS receiver, where the session's fixes go.
@MainActor
public protocol LocationSink: AnyObject {
    /// The newest position. The receiver repeats it for as long as it stays
    /// worth reporting.
    func report(_ fix: LocationFix)
    /// Drops the position the receiver holds: it reports no fix until the
    /// next one.
    func clear()
}

/// One reading of the system's positions, from the change that began it to
/// the next change: what the session hands its position source, and what the
/// source hands every position and failure back through. A callback of an
/// earlier reading reaches a stream the session no longer holds, and is
/// ignored whatever its timestamp says.
@MainActor
public final class LocationStream {
    fileprivate weak var session: LocationSession?
    fileprivate let serial: Int

    fileprivate init(serial: Int) { self.serial = serial }

    /// A position iOS read for this stream. Its `approximate` tag is not
    /// looked at: the class is the grant of the reading that received it.
    public func deliver(_ fix: LocationFix) { session?.deliver(fix, from: self) }

    /// iOS could not read a position for this stream.
    public func failed(_ failure: LocationFailure) { session?.failed(failure, from: self) }
}

/// Shares the device's location with the guest's GNSS receiver while all of
/// these hold, and reads it from iOS only then:
///
/// - the person's Location switch is on;
/// - iOS allows Andarium to use the location while it is in use;
/// - Andarium is in front, and the guest is not held still;
/// - a normal run of the guest is going; and
/// - the guest has powered its receiver (an Android app wants a position).
///
/// The receiver's power events are a level: one repeats, and one can arrive
/// late at a guest's end, so a run's end or a restart is what forgets the
/// power, and an event outside a run is ignored. When any condition ends the
/// reading stops and the held position is dropped at once.
///
/// Every change starts a new reading: an answer of iOS's access that differs
/// from the last (the first answer of a launch excepted when it is Precise), the switch
/// going off, a refusal, the run ending, and a step of the wall clock (the
/// system's notification, or the two clocks disagreeing between two events).
/// Starting one withdraws the receiver's position, discards the position
/// source's manager and gives it a new stream; a position or failure of an
/// earlier stream is ignored, and nothing is seeded from the system's cache:
/// the reading's first position is one its own manager delivers. Leaving the
/// front and the guest stopping its receiver are pauses of the reading, not
/// changes: the position the reading accepted is offered to the receiver
/// again when it goes on (the receiver ages a position from the first time it
/// is given it, so that never makes it younger).
///
/// A position goes to the guest as the class of the reading's grant, whatever
/// the source tagged it, and under reduced access only if it is no finer than
/// iOS gives for an approximate one (`reducedAccuracyFloor`). A position
/// measured at or before the instant the reading began (monotonic clock), one
/// dated ahead of the wall clock, and one an earlier reading accepted are not
/// the reading's. A refusal the system reports ends the reading until the
/// access changes. A device the system cannot place right now keeps the
/// position the receiver holds. A failure shows in `failure` until a
/// position is accepted or a reading starts or ends.
///
/// The session runs on the main actor, where Core Location delivers.
@MainActor
public final class LocationSession {
    private let updates: any LocationUpdates
    private let sink: any LocationSink

    private var switchOn = false
    private var authorization = LocationAuthorization.notDetermined
    private var foreground = false
    private var running = false
    private var receiverPowered = false
    private var locating = false
    /// Whether iOS has answered the question of the access yet (anything but
    /// notDetermined): only the first answer of a launch is no change.
    private var answered = false
    private var deniedUnder: LocationAuthorization?
    private let clocks: LocationClocks
    /// The current reading: the stream its manager delivers to.
    private(set) var stream = LocationStream(serial: 0)
    private var readings = 0
    /// Positions measured at or before this instant (monotonic nanoseconds,
    /// the instant the reading began) are not the reading's. It only moves
    /// forward.
    private var trustedAfter: Int64?
    /// Both clocks as last read, to tell a step of the wall clock.
    private var observed: (wall: Int64, monotonic: Int64)?
    /// The position this reading accepted last: the only one offered to the
    /// receiver again.
    private var held: LocationFix?
    /// The reading each accepted measurement was accepted in, for the last few.
    private var acceptedIn: [LocationFix.Measurement: Int] = [:]
    private var acceptedOrder: [LocationFix.Measurement] = []
    private static let remembered = 16
    /// A step of the wall clock smaller than this is a slew, not a step.
    private static let clockStepNanoseconds: Int64 = 2_000_000_000
    /// How far ahead of the wall clock a position's time may lie (the system's
    /// own clocks differ a little) before it is of an epoch that has passed.
    private static let futureNanoseconds: Int64 = 1_000_000_000

    /// A reduced position is never finer than this many meters, the finest
    /// area iOS gives for an approximate position: a delivery under reduced
    /// access that claims to be finer, or gives no accuracy to show it is
    /// coarse, is a precise one and is never handed to the guest.
    public static let reducedAccuracyFloor = 1_000.0

    /// `clocks` are the two clocks a position is judged by; a test gives its
    /// own.
    public init(updates: any LocationUpdates, sink: any LocationSink, clocks: LocationClocks = .system) {
        self.updates = updates
        self.sink = sink
        self.clocks = clocks
        stream.session = self
    }

    /// Whether positions are being read for the guest now.
    public var isLocating: Bool { locating }

    /// What the system last said it could not do, until a position is
    /// accepted or a reading starts or ends.
    public private(set) var failure: LocationFailure?

    /// What is wanted now: `enabled` is the person's switch as the screens
    /// show it, `authorization` what iOS says, `foreground` that Andarium is
    /// active and not holding the guest still, and `running` that a normal
    /// run of the guest has begun and not ended. The end of a run forgets the
    /// receiver's power.
    public func update(enabled: Bool, authorization: LocationAuthorization, foreground: Bool, running: Bool) {
        observeClocks()
        let changed = authorization != self.authorization
        if changed { deniedUnder = nil }
        // The first answer of a launch is no change when it is Precise:
        // nothing could have been read before it. One that reduces the position
        // is, so that whatever the system held from before is not the
        // reading's; and so is a Precise that follows an answer that went
        // (notDetermined again), whose gap the system's cache can span.
        let first = self.authorization == .notDetermined && !answered
        let answer = changed && !(first && authorization == .precise)
        if authorization != .notDetermined { answered = true }
        let ending = (switchOn && !enabled) || (self.running && !running)
        self.switchOn = enabled
        self.authorization = authorization
        self.foreground = foreground
        if !running { receiverPowered = false }
        self.running = running
        if answer || ending { startReading() }
        reconcile()
    }

    /// The guest powered its receiver (true) or stopped it (false). Outside a
    /// run the event is a late one and means nothing.
    public func receiverPower(_ powered: Bool) {
        // A step of the wall clock is a change, and what it withdrew is not
        // given to the receiver that powers on after it.
        observeClocks()
        guard running else { return }
        receiverPowered = powered
        reconcile()
    }

    /// The guest restarted itself: the new boot powers its receiver again if
    /// an application wants it.
    public func guestRestarted() {
        receiverPowered = false
        reconcile()
    }

    /// The wall clock was set (the system says so): a new reading begins,
    /// unless the clocks already showed it.
    public func clockChanged() {
        let before = readings
        observeClocks()
        if readings == before {
            startReading()
            reconcile()
        }
    }

    fileprivate func deliver(_ position: LocationFix, from stream: LocationStream) {
        observeClocks()
        guard stream === self.stream, locating else { return }
        var fix = position
        fix.approximate = authorization.isApproximate
        if fix.approximate, (fix.horizontalAccuracy ?? 0) < Self.reducedAccuracyFloor { return }
        let key = fix.measurement
        guard let measured = measurementInstant(of: fix) else { return }
        if let trustedAfter, measured <= trustedAfter { return }
        if let earlier = acceptedIn[key], earlier != stream.serial { return }
        if acceptedIn[key] == nil {
            acceptedIn[key] = stream.serial
            acceptedOrder.append(key)
            if acceptedOrder.count > Self.remembered { acceptedIn[acceptedOrder.removeFirst()] = nil }
        }
        held = fix
        failure = nil
        sink.report(fix)
    }

    /// A refusal drops the receiver's position and ends the reading, which
    /// starts again when the access changes. "Cannot place the device now"
    /// is what iOS says when it has nothing new, as a device that stands
    /// still does: the receiver keeps the position it holds (its own bound
    /// and the widening of its accuracy apply), the reading goes on, and
    /// the failure shows in `failure` until the next position. Outside a
    /// reading, or of an earlier one, it means nothing.
    fileprivate func failed(_ failure: LocationFailure, from stream: LocationStream) {
        // The refusal of the current reading is latched before the clocks can
        // replace the reading it belongs to: the event that finds a step of the
        // wall clock must still end the reading.
        guard stream === self.stream, locating, self.failure != failure else {
            observeClocks()
            return
        }
        guard failure == .denied else {
            self.failure = failure
            observeClocks()
            return
        }
        startReading()
        deniedUnder = authorization
        observeClocks()
        self.failure = failure
    }

    private var wanted: Bool {
        switchOn && authorization.allowsLocating && foreground && running && receiverPowered
            && deniedUnder == nil
    }

    /// Everything that changes starts a new reading, at once: the receiver's
    /// position is withdrawn, the source's manager is discarded, and what the
    /// last reading accepted and what it was owed is forgotten. `reconcile`
    /// starts the new one when it is wanted.
    private func startReading() {
        let now = clocks.monotonic()
        trustedAfter = max(trustedAfter ?? now, now)
        readings += 1
        stream = LocationStream(serial: readings)
        stream.session = self
        held = nil
        failure = nil
        locating = false
        sink.clear()
        updates.discard()
    }

    /// Reads both clocks, and when the wall clock has moved by more than the
    /// monotonic clock since the last time, it has been set: nothing measured
    /// until now can be told from another epoch of it, and a new reading
    /// begins.
    private func observeClocks() {
        let wall = clocks.wall()
        let monotonic = clocks.monotonic()
        defer { observed = (wall, monotonic) }
        guard let last = observed else { return }
        let step = wall - (last.wall + (monotonic - last.monotonic))
        guard step > Self.clockStepNanoseconds || step < -Self.clockStepNanoseconds else { return }
        startReading()
        reconcile()
    }

    /// The instant on the monotonic clock `fix` was measured at: the monotonic
    /// now less how far its time lies behind the wall clock. A time further
    /// ahead of the wall clock than the clocks can differ belongs to an epoch
    /// that has passed, and is no instant.
    private func measurementInstant(of fix: LocationFix) -> Int64? {
        let age = clocks.wall() - fix.utcNanoseconds
        if age < -Self.futureNanoseconds { return nil }
        return clocks.monotonic() - max(age, 0)
    }

    private func reconcile() {
        let want = wanted
        if want, !locating {
            locating = true
            failure = nil
            updates.start(stream)
            if let held { sink.report(held) }
        } else if !want, locating {
            locating = false
            failure = nil
            updates.stop()
            sink.clear()
        }
    }
}

/// The two clocks a position is judged by. The wall clock (UTC, nanoseconds
/// since 1970) is the one positions are timed by and may be set; the
/// monotonic one (nanoseconds, counting the time the device sleeps) is never
/// set.
public struct LocationClocks: Sendable {
    public var wall: @MainActor () -> Int64
    public var monotonic: @MainActor () -> Int64

    public init(wall: @escaping @MainActor () -> Int64, monotonic: @escaping @MainActor () -> Int64) {
        self.wall = wall
        self.monotonic = monotonic
    }

    public static let system = LocationClocks(
        wall: { Int64(clock_gettime_nsec_np(CLOCK_REALTIME)) },
        monotonic: { Int64(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)) })
}
