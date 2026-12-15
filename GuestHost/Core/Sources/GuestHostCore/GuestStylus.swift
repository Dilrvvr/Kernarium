// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The guest's stylus as the host drives it: what UIKit says of an Apple
/// Pencil, as plain values, in; the samples of `send_stylus` (runtime API 58),
/// out. The state machine here is the whole of the host's rule for the stylus
/// (darwin/device/input/README.md states the device it feeds); the view only
/// turns UIKit's events into the values below.

/// One sample for the guest's stylus: the fields of the runtime's
/// `kernarium_runtime_stylus_sample`, in the touchscreen's range.
public struct GuestStylusSample: Equatable, Sendable {
    public var x: Double
    public var y: Double
    /// The contact's force as a fraction of the stylus's maximum; not read
    /// while `noForce`.
    public var force: Double
    public var noForce: Bool
    public var altitude: Double
    public var azimuthX: Double
    public var azimuthY: Double
    public var distance: Double
    public var inRange: Bool
    public var contact: Bool
    public var eraser: Bool
    public var button: Bool

    public init(
        x: Double, y: Double, force: Double = 0, noForce: Bool = true, altitude: Double = .pi / 2,
        azimuthX: Double = 0, azimuthY: Double = 0, distance: Double = 0, inRange: Bool = false,
        contact: Bool = false, eraser: Bool = false, button: Bool = false
    ) {
        self.x = x
        self.y = y
        self.force = force
        self.noForce = noForce
        self.altitude = altitude
        self.azimuthX = azimuthX
        self.azimuthY = azimuthY
        self.distance = distance
        self.inRange = inRange
        self.contact = contact
        self.eraser = eraser
        self.button = button
    }
}

/// Where the Pencil is, and how it is held, at one UIKit callback. The
/// position is in the guest's touchscreen range and already clamped into it;
/// `inside` says whether the view's point lay over the guest's display.
public struct GuestStylusPose: Equatable, Sendable {
    public var x: Double
    public var y: Double
    public var inside: Bool
    /// UIKit's force and the largest force the Pencil reports. A hover has
    /// neither.
    public var force: Double
    public var maximumForce: Double
    /// Radians above the glass (0 flat, a quarter turn upright), and the
    /// vector from the tip toward the cap in the view's frame.
    public var altitude: Double
    public var azimuthX: Double
    public var azimuthY: Double
    /// A hover's height, 0 at the glass through 1.
    public var distance: Double

    public init(
        x: Double, y: Double, inside: Bool = true, force: Double = 0, maximumForce: Double = 0,
        altitude: Double = .pi / 2, azimuthX: Double = 0, azimuthY: Double = 0, distance: Double = 0
    ) {
        self.x = x
        self.y = y
        self.inside = inside
        self.force = force
        self.maximumForce = maximumForce
        self.altitude = altitude
        self.azimuthX = azimuthX
        self.azimuthY = azimuthY
        self.distance = distance
    }
}

/// What the iPad's own Pencil setting says an interaction does
/// (`UIPencilInteraction.preferredTapAction`, `preferredSqueezeAction`): the
/// guest acts only on a setting that leaves the interaction to the application.
public enum GuestPencilAction: Equatable, Sendable {
    /// The person turned the interaction off.
    case ignore
    /// A system shortcut runs; the system acts itself.
    case systemShortcut
    /// Any action an application carries out.
    case application
}

public enum GuestPencilPhase: Equatable, Sendable {
    case began, changed, ended, cancelled
}

/// The stylus's state toward the guest.
@MainActor
public final class GuestStylusState {
    public enum Phase: Equatable, Sendable {
        case out, hover, contact
    }

    /// A view's right to drive the state, given by `attach()`. A call that
    /// carries a retired one is rejected.
    public struct Owner: Equatable, Sendable {
        fileprivate let value: UInt64
    }

    /// Where the samples go.
    public typealias Sink = @MainActor (GuestStylusSample) -> Void

    public private(set) var phase = Phase.out
    /// The user's choice of the eraser end, which a double tap toggles. It
    /// outlives every forced release.
    public private(set) var eraserMode = false
    public private(set) var button = false
    /// Counts the forced releases: a stale callback can tell the state moved
    /// on.
    public private(set) var generation: UInt64 = 0
    /// UIKit has reported an in-display hover that has not ended.
    public private(set) var hoverActive = false

    /// Whether the guest is in front and running. Nothing is sent while it is
    /// not, and going inactive is a forced release.
    public var isActive = true {
        didSet {
            guard isActive != oldValue, !isActive else { return }
            releaseAll()
        }
    }

    private let sink: Sink
    private var ownerValue: UInt64 = 0
    private var nextOwner: UInt64 = 0
    /// The Pencil touch the state follows (UIKit's identity of it), and the
    /// ones a forced release left behind, whose samples are dropped until
    /// UIKit ends them.
    private var touch: AnyHashable?
    private var staleTouches = Set<AnyHashable>()
    /// The tool of the stroke in contact: it does not change while the tip is
    /// down.
    private var latchedEraser = false
    /// The last sample sent while in range; its pose is where a lift, a tool
    /// change and a button change take place.
    private var current: GuestStylusSample?
    /// Where the last sample of any kind was.
    private var lastPosition = (x: 0.0, y: 0.0)
    /// A force of exactly 0 with a positive maximum is an unknown force until
    /// a non-zero one has been seen in the run.
    private var sawForce = false
    /// When the last send returned, on the clock below: the guest stamps a
    /// report as it arrives.
    private var lastReport = -Double.infinity
    private let clock: () -> Double
    typealias HoverSleep = @MainActor (
        ContinuousClock.Instant, @escaping @MainActor () -> Void
    ) -> Task<Void, Never>
    private let hoverClock: () -> ContinuousClock.Instant
    private let hoverSleep: HoverSleep
    private var hoverDeadline: ContinuousClock.Instant
    private var hoverExpiry: Task<Void, Never>?
    private var hoverGeneration: UInt64 = 0

    // UIKit can go silent on an edge flick or a lift out of range. The
    // measured live hover stream delivered samples about every 17 ms.
    private static let hoverSilence: Duration = .milliseconds(250)

    /// Seconds. A lift takes its own point as a last contact sample before the
    /// release only when the last report went out this long before: UIKit often
    /// delivers touchesEnded in the turn of the last touchesMoved, and the
    /// guest would stamp that sample and the release microseconds apart and
    /// read a fling from a pen at rest. Half a 120 Hz frame sorts the lifts
    /// of that turn from the ones a frame or more later.
    public static let liftSampleSpacing: Double = 0.004

    /// `clock` reads seconds on a monotonic clock, not `systemUptime`.
    public convenience init(sink: @escaping Sink, clock: @escaping () -> Double = { MonotonicClock.continuousSeconds() }) {
        self.init(sink: sink, clock: clock, hoverClock: { .now }, hoverSleep: { deadline, wake in
            Task {
                do { try await Task.sleep(until: deadline, clock: .continuous) } catch { return }
                guard !Task.isCancelled else { return }
                wake()
            }
        })
    }

    init(
        sink: @escaping Sink, clock: @escaping () -> Double,
        hoverClock: @escaping () -> ContinuousClock.Instant, hoverSleep: @escaping HoverSleep
    ) {
        self.sink = sink
        self.clock = clock
        self.hoverClock = hoverClock
        self.hoverSleep = hoverSleep
        hoverDeadline = hoverClock()
    }

    isolated deinit { hoverExpiry?.cancel() }

    // MARK: Owners

    /// A view takes the state over. The previous owner's state is released and
    /// its token retired, once for each attach.
    public func attach() -> Owner {
        releaseAll()
        staleTouches.removeAll()
        nextOwner &+= 1
        ownerValue = nextOwner
        return Owner(value: ownerValue)
    }

    /// The owner goes away: its state is released and nobody owns the state
    /// until the next attach. A token that has been retired already does
    /// nothing, so a view that outlives its replacement cannot release the
    /// replacement's stroke.
    public func retire(_ owner: Owner) {
        guard owns(owner) else { return }
        releaseAll()
        ownerValue = 0
    }

    /// A forced release asked for by the owner (a view that left its window,
    /// a display mode change, the application leaving the front).
    public func release(_ owner: Owner) {
        guard owns(owner) else { return }
        releaseAll()
    }

    /// A forced release by whoever runs the guest: the guest reset, paused or
    /// is no longer in front.
    public func release() {
        releaseAll()
    }

    /// A run begins: nothing is held, and the Pencil's force is unknown again.
    public func runBegan() {
        releaseAll()
        sawForce = false
    }

    private func owns(_ owner: Owner) -> Bool {
        owner.value != 0 && owner.value == ownerValue
    }

    // MARK: Touches

    /// A Pencil touch began; `pose` is nil when the view has no position for
    /// it (no display to map to, or a location that is not a number). A second
    /// touch, while the first is down, is ignored.
    public func touchBegan(_ owner: Owner, touch identity: AnyHashable, pose: GuestStylusPose?) {
        guard owns(owner), isActive, touch == nil, !staleTouches.contains(identity) else { return }
        touch = identity
        guard let pose = pose.flatMap(valid) else {
            // With no mapped point, end the guest's hover and keep tracking
            // the touch in case a later sample has a position.
            endHover()
            return
        }
        guard pose.inside else {
            clearHover()
            return
        }
        beginContact(pose)
    }

    /// The samples of one move, in order: UIKit's coalesced touches.
    public func touchMoved(_ owner: Owner, touch identity: AnyHashable, poses: [GuestStylusPose]) {
        guard owns(owner), isActive, touch == identity else { return }
        for pose in poses.compactMap(valid) {
            if pose.inside {
                if phase == .contact {
                    sendContact(pose)
                } else {
                    // The tip came back over the display: a new stroke.
                    beginContact(pose)
                }
            } else {
                hoverActive = false
                guard phase == .contact else { continue }
                // Over the edge: the last point on it, then the lift.
                sendContact(pose)
                sendOut()
                phase = .out
            }
        }
    }

    /// The touch ended at `pose` (nil: where it was last known).
    public func touchEnded(_ owner: Owner, touch identity: AnyHashable, pose: GuestStylusPose?) {
        guard owns(owner) else { return }
        guard staleTouches.remove(identity) == nil else { return }
        guard touch == identity else { return }
        touch = nil
        let pose = pose.flatMap(valid)
        if pose?.inside == false { hoverActive = false }
        guard isActive, phase == .contact else { return }
        if let pose, let current, pose.x != current.x || pose.y != current.y,
            clock() - lastReport >= Self.liftSampleSpacing
        {
            // The final point goes with the force the stroke had: the force
            // UIKit reports as the tip leaves is not a stroke's. In the turn
            // of the last report the lift is where that report was.
            emit(GuestStylusSample(
                x: pose.x, y: pose.y, force: current.force, noForce: current.noForce, altitude: pose.altitude,
                azimuthX: pose.azimuthX, azimuthY: pose.azimuthY, distance: 0, inRange: true, contact: true,
                eraser: latchedEraser, button: button))
        }
        lift()
    }

    /// The touch was cancelled: it ends as a lift, without a final point.
    public func touchCancelled(_ owner: Owner, touch identity: AnyHashable) {
        touchEnded(owner, touch: identity, pose: nil)
    }

    // MARK: Hover

    /// The Pencil hovers over the view (a hover recogniser's began or
    /// changed).
    public func hoverChanged(_ owner: Owner, pose: GuestStylusPose) {
        guard owns(owner), isActive, let pose = valid(pose) else { return }
        guard pose.inside else {
            clearHover()
            return
        }
        hoverActive = true
        // The tip is down: the hover is noted and the contact keeps the guest.
        guard touch == nil else { return }
        sendHover(pose)
        refreshHoverExpiry()
    }

    /// UIKit's hover ended, was cancelled or failed. It is processed whatever
    /// the last hover said.
    public func hoverEnded(_ owner: Owner) {
        guard owns(owner) else { return }
        clearHover()
    }

    private func clearHover() {
        hoverActive = false
        // Only a guest contact holds the hover's end back (the lift decides
        // then); a hover the guest still shows ends with UIKit's.
        endHover()
    }

    private func refreshHoverExpiry() {
        hoverDeadline = hoverClock() + Self.hoverSilence
        // Keep one sleeping task. A new sample moves its deadline without
        // creating a task at the rate of hover callbacks.
        guard hoverExpiry == nil else { return }
        sleepUntilHoverExpiry()
    }

    private func sleepUntilHoverExpiry() {
        let generation = hoverGeneration
        hoverExpiry = hoverSleep(hoverDeadline) { [weak self] in
            guard let self, self.hoverGeneration == generation else { return }
            if self.hoverClock() < self.hoverDeadline {
                self.sleepUntilHoverExpiry()
            } else {
                self.clearHover()
            }
        }
    }

    private func stopHoverExpiry() {
        hoverGeneration &+= 1
        hoverExpiry?.cancel()
        hoverExpiry = nil
    }

    // MARK: Interactions

    /// The Pencil's double tap. With the iPad's setting on, it switches
    /// between the pen and the eraser: at once while out of contact, at the
    /// next lift while the tip is down.
    public func doubleTap(_ owner: Owner, action: GuestPencilAction) {
        guard owns(owner), isActive, action == .application else { return }
        eraserMode.toggle()
        guard phase == .hover, let at = current else { return }
        sendOut()
        phase = .out
        sendHover(GuestStylusPose(
            x: at.x, y: at.y, altitude: at.altitude, azimuthX: at.azimuthX, azimuthY: at.azimuthY,
            distance: at.distance))
    }

    /// A squeeze: the barrel button is held from its beginning to its end,
    /// with the iPad's setting on.
    public func squeeze(_ owner: Owner, phase squeezePhase: GuestPencilPhase, action: GuestPencilAction) {
        guard owns(owner), isActive else { return }
        switch squeezePhase {
        case .began:
            guard action == .application, !button else { return }
            button = true
        case .changed:
            return
        case .ended, .cancelled:
            // A release is always one, whatever the setting says by now.
            guard button else { return }
            button = false
        }
        resend()
    }

    // MARK: Transitions

    /// A hover the guest holds ends: proximity out at its last position.
    private func endHover() {
        guard phase == .hover else { return }
        stopHoverExpiry()
        sendOut()
        phase = .out
    }

    private func beginContact(_ pose: GuestStylusPose) {
        stopHoverExpiry()
        latchedEraser = eraserMode
        phase = .contact
        sendContact(pose)
    }

    /// The tip comes off the glass: to hover if UIKit says the Pencil still
    /// hovers, else out. A tool the person switched meanwhile goes in with
    /// the next entry, so out and in again.
    private func lift() {
        guard let at = current else {
            phase = .out
            return
        }
        let pending = latchedEraser != eraserMode
        let hover = GuestStylusPose(
            x: at.x, y: at.y, altitude: at.altitude, azimuthX: at.azimuthX, azimuthY: at.azimuthY)
        if pending {
            sendOut()
            phase = .out
            if hoverActive { sendHover(hover) }
        } else if hoverActive {
            sendHover(hover)
        } else {
            sendOut()
            phase = .out
        }
        if phase == .hover { refreshHoverExpiry() }
    }

    /// The neutral report and the state out: whatever the Pencil was doing
    /// ends, and what UIKit still says of it is a fresh start.
    private func releaseAll() {
        stopHoverExpiry()
        generation &+= 1
        if let touch {
            staleTouches.insert(touch)
            self.touch = nil
        }
        if phase != .out {
            sendOut()
            phase = .out
        }
        button = false
        hoverActive = false
        current = nil
    }

    /// The current sample again, with the button as it is now.
    private func resend() {
        guard phase != .out, var sample = current else { return }
        sample.button = button
        emit(sample)
    }

    // MARK: Samples

    /// The pose with its position and direction in terms the encoder reads: a
    /// pose whose position is not finite is dropped.
    private func valid(_ pose: GuestStylusPose) -> GuestStylusPose? {
        guard pose.x.isFinite, pose.y.isFinite else { return nil }
        return pose
    }

    private func sendContact(_ pose: GuestStylusPose) {
        let (force, unknown) = normalizedForce(of: pose)
        emit(GuestStylusSample(
            x: pose.x, y: pose.y, force: force, noForce: unknown, altitude: pose.altitude,
            azimuthX: pose.azimuthX, azimuthY: pose.azimuthY, distance: 0, inRange: true, contact: true,
            eraser: latchedEraser, button: button))
    }

    private func sendHover(_ pose: GuestStylusPose) {
        phase = .hover
        emit(GuestStylusSample(
            x: pose.x, y: pose.y, altitude: pose.altitude, azimuthX: pose.azimuthX, azimuthY: pose.azimuthY,
            distance: pose.distance, inRange: true, contact: false, eraser: eraserMode, button: button))
    }

    /// Out of range at the last position: a lift to nothing, and the neutral
    /// report of a forced release.
    private func sendOut() {
        let at = current
        emit(GuestStylusSample(
            x: at?.x ?? lastPosition.x, y: at?.y ?? lastPosition.y, altitude: at?.altitude ?? .pi / 2,
            azimuthX: at?.azimuthX ?? 0, azimuthY: at?.azimuthY ?? 0, inRange: false, contact: false,
            eraser: false, button: false))
    }

    private func emit(_ sample: GuestStylusSample) {
        lastPosition = (sample.x, sample.y)
        current = sample.inRange ? sample : current
        sink(sample)
        // Stamped when the send has returned: it waits for the runtime's input
        // lock, and the guest stamps the report as it arrives, so a stall
        // before it is not spacing between this report and the next.
        lastReport = clock()
    }

    /// The force as the fraction of the Pencil's maximum, or unknown: the
    /// maximum is not a positive number, the force is not a number, or the
    /// force is exactly 0 with no non-zero one seen in the run (a Pencil that
    /// has no sensor reports 0 for every contact).
    private func normalizedForce(of pose: GuestStylusPose) -> (Double, Bool) {
        guard pose.force.isFinite, pose.maximumForce.isFinite, pose.maximumForce > 0 else { return (0, true) }
        if pose.force == 0, !sawForce { return (0, true) }
        if pose.force > 0 { sawForce = true }
        return (min(max(pose.force / pose.maximumForce, 0), 1), false)
    }
}

/// When the display is open to a fresh Pencil interaction, as both applications
/// decide it (`GuestStylusState.isActive`). Every term must hold: a stroke the
/// guest cannot take is not begun, since the guest's input ring discards what
/// was queued before it runs again (a resume that has not run yet), and what
/// the display held when a term fails is released.
public struct GuestStylusAdmission: Equatable, Sendable {
    /// A run is in front and its input devices exist: not before the first
    /// boot is ready, between two boots, or after the run.
    public var runIsLive: Bool
    /// The application is the active one: not from its resigning to its next
    /// activation, whatever UIKit still says of a hover meanwhile.
    public var applicationIsActive: Bool
    /// The guest is awake: no resume is under way, so its input runs.
    public var guestIsAwake: Bool
    /// Something else holds the guest still or covers its display: a pause
    /// for want of space, a sheet over it.
    public var heldElsewhere: Bool

    public init(runIsLive: Bool, applicationIsActive: Bool, guestIsAwake: Bool, heldElsewhere: Bool) {
        self.runIsLive = runIsLive
        self.applicationIsActive = applicationIsActive
        self.guestIsAwake = guestIsAwake
        self.heldElsewhere = heldElsewhere
    }

    public var isOpen: Bool {
        runIsLive && applicationIsActive && guestIsAwake && !heldElsewhere
    }
}

/// Which of a view's touches are the stylus's. A Pencil touch is the
/// stylus's from the moment it begins, when the guest has a stylus; every
/// other touch, and a Pencil touch on a guest without one, is as it was
/// before the stylus existed. A touch keeps its destination to its end.
public struct GuestStylusRouting<Identifier: Hashable> {
    public enum Destination: Equatable, Sendable {
        case stylus
        /// The finger path, or the pointer's, whichever the view decides.
        case other
    }

    private var stylusTouches = Set<Identifier>()

    public init() {}

    public mutating func begin(_ id: Identifier, isPencil: Bool, hasStylus: Bool) -> Destination {
        guard isPencil, hasStylus else { return .other }
        stylusTouches.insert(id)
        return .stylus
    }

    /// Where a move, an end or a cancel of `id` goes: where its beginning went.
    public func follow(_ id: Identifier) -> Destination {
        stylusTouches.contains(id) ? .stylus : .other
    }

    public mutating func finish(_ id: Identifier) {
        stylusTouches.remove(id)
    }
}
