// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import GuestHostCore

/// The samples the state sends, and the state that sends them.
@MainActor
private final class Run {
    let state: GuestStylusState
    let owner: GuestStylusState.Owner

    /// The state's clock. Every read is one 120 Hz frame after the last, so a
    /// lift is a frame after the report before it unless a row stops the clock
    /// (`step` 0) and sets the time itself.
    final class Time {
        var now = 0.0
        var step = 1.0 / 120
        /// Seconds every send takes before it returns: the runtime's input
        /// lock can make one wait.
        var stall = 0.0
        func read() -> Double {
            now += step
            return now
        }
    }

    @MainActor
    final class HoverTime {
        struct Wake {
            let deadline: ContinuousClock.Instant
            let action: @MainActor () -> Void
            let task: Task<Void, Never>
        }

        private var now = ContinuousClock.now
        private(set) var wake: Wake?

        func read() -> ContinuousClock.Instant { now }

        func sleep(until deadline: ContinuousClock.Instant, wake action: @escaping @MainActor () -> Void)
            -> Task<Void, Never>
        {
            let task = Task<Void, Never> {}
            wake = Wake(deadline: deadline, action: action, task: task)
            return task
        }

        func advance(_ duration: Duration) {
            now += duration
            if let wake, wake.deadline <= now {
                self.wake = nil
                if !wake.task.isCancelled { wake.action() }
            }
        }
    }

    let hoverTime: HoverTime
    let time: Time

    init() {
        let box = Box()
        let time = Time()
        let hoverTime = HoverTime()
        let state = GuestStylusState(
            sink: {
                box.samples.append($0)
                time.now += time.stall
            }, clock: { time.read() }, hoverClock: hoverTime.read, hoverSleep: hoverTime.sleep)
        self.state = state
        owner = state.attach()
        self.box = box
        self.time = time
        self.hoverTime = hoverTime
    }

    private let box: Box

    /// What was sent since the last call.
    func taken() -> [GuestStylusSample] {
        defer { box.samples = [] }
        return box.samples
    }

    final class Box {
        var samples: [GuestStylusSample] = []
    }
}

private func pose(
    _ x: Double, _ y: Double, inside: Bool = true, force: Double = 0.5, distance: Double = 0
) -> GuestStylusPose {
    GuestStylusPose(
        x: x, y: y, inside: inside, force: force, maximumForce: 1, altitude: 1, azimuthX: 1, azimuthY: 0,
        distance: distance)
}

/// A report's shape: in range, in contact, with the pen (false) or the eraser.
private struct Shape: Equatable, CustomStringConvertible {
    var inRange: Bool
    var contact: Bool
    var eraser: Bool
    var button = false
    var description: String { "range \(inRange) contact \(contact) eraser \(eraser) button \(button)" }

    init(_ sample: GuestStylusSample) {
        inRange = sample.inRange
        contact = sample.contact
        eraser = sample.eraser
        button = sample.button
    }

    init(inRange: Bool, contact: Bool, eraser: Bool = false, button: Bool = false) {
        self.inRange = inRange
        self.contact = contact
        self.eraser = eraser
        self.button = button
    }

    static let out = Shape(inRange: false, contact: false)
    static let hover = Shape(inRange: true, contact: false)
    static let touch = Shape(inRange: true, contact: true)
}

private func shapes(_ samples: [GuestStylusSample]) -> [Shape] {
    samples.map { Shape($0) }
}

private var finger: AnyHashable { 1 }
private var other: AnyHashable { 2 }

// MARK: U5, the table of transitions

@MainActor
struct GuestStylusTransitionTests {
    @Test func aTouchThatBeginsInsideIsAContactAndEndsInALiftToNothing() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        #expect(shapes(run.taken()) == [.touch])
        #expect(run.state.phase == .contact)
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 200))
        #expect(shapes(run.taken()) == [.out])
        #expect(run.state.phase == .out)
    }

    @Test func eachCoalescedSampleIsOneReportAndAStationaryChangeIsOne() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        _ = run.taken()
        run.state.touchMoved(
            run.owner, touch: finger,
            poses: [pose(110, 200), pose(110, 200, force: 0.7), pose(120, 205)])
        let sent = run.taken()
        #expect(sent.count == 3)
        #expect(sent.map(\.x) == [110, 110, 120])
        #expect(sent.map(\.force) == [0.5, 0.7, 0.5])
        #expect(sent.allSatisfy { $0.contact && $0.inRange })
    }

    @Test func theFinalPointGoesFirstWhenItChangedAndKeepsTheStrokesForce() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200, force: 0.8))
        _ = run.taken()
        // UIKit reports a force of 0 as the tip leaves.
        run.state.touchEnded(run.owner, touch: finger, pose: pose(104, 200, force: 0))
        let sent = run.taken()
        #expect(shapes(sent) == [.touch, .out])
        #expect(sent[0].x == 104)
        #expect(sent[0].force == 0.8)
        #expect(sent[1].x == 104 && sent[1].y == 200)
    }

    @Test func aTouchThatEndsWhereItWasHasNoExtraPoint() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        _ = run.taken()
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 200))
        #expect(shapes(run.taken()) == [.out])
    }

    @Test func aCancelIsALiftWithoutTheFinalPoint() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(150, 200)])
        _ = run.taken()
        run.state.touchCancelled(run.owner, touch: finger)
        let sent = run.taken()
        #expect(shapes(sent) == [.out])
        #expect(sent[0].x == 150)
        #expect(run.state.phase == .out)
    }

    @Test func aSecondPencilTouchIsIgnoredWhileTheFirstIsDown() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        _ = run.taken()
        run.state.touchBegan(run.owner, touch: other, pose: pose(500, 500))
        run.state.touchMoved(run.owner, touch: other, poses: [pose(510, 500)])
        run.state.touchEnded(run.owner, touch: other, pose: pose(510, 500))
        #expect(run.taken().isEmpty)
        #expect(run.state.phase == .contact)
    }

    @Test func movingOffTheDisplayLiftsAtTheEdgeAndComingBackIsANewStroke() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(32000, 200))
        _ = run.taken()
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(32767, 200, inside: false)])
        let leaving = run.taken()
        #expect(shapes(leaving) == [.touch, .out])
        #expect(leaving[0].x == 32767)
        #expect(run.state.phase == .out)
        // Outside: nothing.
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(32767, 300, inside: false)])
        #expect(run.taken().isEmpty)
        // Back inside: a new stroke.
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(32700, 300)])
        #expect(shapes(run.taken()) == [.touch])
        run.state.touchEnded(run.owner, touch: finger, pose: pose(32700, 300))
        #expect(shapes(run.taken()) == [.out])
    }

    @Test func aTouchThatBeginsBesideTheDisplayWaitsForItAndEndingItOutsideSendsNothing() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(0, 200, inside: false))
        #expect(run.taken().isEmpty)
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(0, 210, inside: false)])
        #expect(run.taken().isEmpty)
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(5, 210)])
        #expect(shapes(run.taken()) == [.touch])
        run.state.touchEnded(run.owner, touch: finger, pose: pose(5, 210))
        run.state.touchBegan(run.owner, touch: other, pose: pose(0, 0, inside: false))
        run.state.touchEnded(run.owner, touch: other, pose: pose(0, 0, inside: false))
        #expect(shapes(run.taken()) == [.out])
    }

    @Test func aHoverInsideIsProximityInAndOutsideIsProximityOut() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100, distance: 0.4))
        let entered = run.taken()
        #expect(shapes(entered) == [.hover])
        #expect(entered[0].distance == 0.4)
        run.state.hoverChanged(run.owner, pose: pose(110, 100, distance: 0.2))
        #expect(shapes(run.taken()) == [.hover])
        run.state.hoverChanged(run.owner, pose: pose(32767, 100, inside: false))
        #expect(shapes(run.taken()) == [.out])
        #expect(run.state.phase == .out)
        // Outside again: nothing, and back inside: in again.
        run.state.hoverChanged(run.owner, pose: pose(32767, 120, inside: false))
        #expect(run.taken().isEmpty)
        run.state.hoverChanged(run.owner, pose: pose(32000, 120))
        #expect(shapes(run.taken()) == [.hover])
    }

    @Test func aHoverAtTheGlassStaysAHover() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100, distance: 0))
        let sent = run.taken()
        #expect(shapes(sent) == [.hover])
        #expect(sent[0].distance == 0)
    }

    @Test func aHoverEndsInProximityOut() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        _ = run.taken()
        run.state.hoverEnded(run.owner)
        #expect(shapes(run.taken()) == [.out])
        #expect(!run.state.hoverActive)
    }

    @Test func aTouchFromHoverIsAContactAndTheLiftGoesBackToHoverWhileTheHoverLasts() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [.hover, .touch])
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [.hover])
        #expect(run.state.phase == .hover)
        run.state.hoverEnded(run.owner)
        #expect(shapes(run.taken()) == [.out])
    }

    @Test func aHoverThatEndedBeforeTheTouchBeganLeavesNoHoverAfterTheLift() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.hoverEnded(run.owner)
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        _ = run.taken()
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [.out])
        #expect(run.state.phase == .out)
    }

    @Test func aHoverThatEndsAfterTheTouchBeganSendsNothingAndTheLiftGoesOut() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        _ = run.taken()
        run.state.hoverEnded(run.owner)
        #expect(run.taken().isEmpty)
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [.out])
    }

    enum HoverEntry: Sendable { case direct, refresh, lift }

    @Test(arguments: [HoverEntry.direct, .refresh, .lift])
    func hoverExpiresAtTheBoundary(entry: HoverEntry) {
        let run = Run()
        let changed = pose(110, 100, distance: 0.6)
        run.state.hoverChanged(run.owner, pose: changed)
        switch entry {
        case .direct: break
        case .refresh:
            run.hoverTime.advance(.milliseconds(100))
            // A stationary sample still confirms proximity.
            run.state.hoverChanged(run.owner, pose: changed)
        case .lift:
            run.state.touchBegan(run.owner, touch: finger, pose: changed)
            run.hoverTime.advance(.seconds(1))
            #expect(run.state.phase == .contact)
            run.state.touchEnded(run.owner, touch: finger, pose: changed)
        }
        let before = run.taken()
        #expect(before.last.map(Shape.init) == .hover)
        #expect(before.last?.distance == (entry == .lift ? 0 : 0.6))

        run.hoverTime.advance(.milliseconds(249))
        #expect(run.taken().isEmpty)
        #expect(run.state.phase == .hover)
        run.hoverTime.advance(.milliseconds(1))
        let exit = run.taken()
        #expect(shapes(exit) == [.out])
        #expect(exit.first?.x == 110)
        #expect(!run.state.hoverActive)
        run.state.hoverEnded(run.owner)
        #expect(run.taken().isEmpty)

        run.state.hoverChanged(run.owner, pose: changed)
        #expect(shapes(run.taken()) == [.hover])
    }

    @Test func aCancelledHoverWakeCannotEndTheNextStroke() throws {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        let old = try #require(run.hoverTime.wake)
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        _ = run.taken()
        #expect(old.task.isCancelled)
        run.hoverTime.advance(.milliseconds(250))
        old.action()
        #expect(run.state.phase == .contact)
        #expect(run.state.hoverActive)
        #expect(run.taken().isEmpty)
        run.state.touchEnded(run.owner, touch: finger, pose: nil)
        #expect(shapes(run.taken()) == [.hover])
    }

    @Test(arguments: [false, true])
    func releaseCancelsExpiry(deactivate: Bool) throws {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        let armed = try #require(run.hoverTime.wake)
        _ = run.taken()
        if deactivate {
            run.state.isActive = false
        } else {
            run.state.release()
        }
        #expect(shapes(run.taken()) == [.out])
        #expect(armed.task.isCancelled)
        run.hoverTime.advance(.milliseconds(250))
        armed.action()
        #expect(run.taken().isEmpty)
    }

    @Test func deallocationCancelsExpiry() throws {
        let armed = try { () -> Run.HoverTime.Wake in
            let run = Run()
            run.state.hoverChanged(run.owner, pose: pose(100, 100))
            return try #require(run.hoverTime.wake)
        }()
        #expect(armed.task.isCancelled)
    }

    @Test func expiryReleasesTheEraserAndButtonWithoutRenewingProximity() {
        let run = Run()
        run.state.doubleTap(run.owner, action: .application)
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.hoverTime.advance(.milliseconds(249))
        run.state.squeeze(run.owner, phase: .began, action: .application)
        #expect(run.taken().last?.button == true)
        run.hoverTime.advance(.milliseconds(1))
        #expect(shapes(run.taken()) == [.out])
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [Shape(inRange: true, contact: false, eraser: true, button: true)])
    }

    enum OutsideContact: Sendable { case move, hover, lift, endWhileOut, moveWhileOut }

    @Test(arguments: [OutsideContact.move, .hover, .lift, .endWhileOut, .moveWhileOut])
    func outsideContactEvidenceClearsTheHoverNote(edge: OutsideContact) {
        let run = Run()
        let inside = pose(100, 100)
        let outside = pose(0, 100, inside: false)
        run.state.hoverChanged(run.owner, pose: inside)
        run.state.touchBegan(run.owner, touch: finger, pose: inside)
        _ = run.taken()
        switch edge {
        case .move:
            run.state.touchMoved(run.owner, touch: finger, poses: [outside, inside])
            #expect(shapes(run.taken()) == [.touch, .out, .touch])
        case .hover:
            run.state.hoverChanged(run.owner, pose: outside)
            #expect(run.taken().isEmpty)
        case .lift:
            run.time.step = 0
            run.state.touchEnded(run.owner, touch: finger, pose: outside)
            #expect(shapes(run.taken()) == [.out])
        case .endWhileOut, .moveWhileOut:
            run.state.touchMoved(run.owner, touch: finger, poses: [outside])
            #expect(shapes(run.taken()) == [.touch, .out])
            run.state.hoverChanged(run.owner, pose: inside)
            #expect(run.state.hoverActive)
            if edge == .endWhileOut {
                run.state.touchEnded(run.owner, touch: finger, pose: outside)
                #expect(run.taken().isEmpty)
            } else {
                run.state.touchMoved(run.owner, touch: finger, poses: [outside])
                #expect(run.taken().isEmpty)
                run.state.touchMoved(run.owner, touch: finger, poses: [inside])
                run.state.touchEnded(run.owner, touch: finger, pose: inside)
                #expect(shapes(run.taken()) == [.touch, .out])
            }
        }
        #expect(!run.state.hoverActive)
        if edge == .move || edge == .hover {
            run.state.touchEnded(run.owner, touch: finger, pose: inside)
            #expect(shapes(run.taken()) == [.out])
        }
        run.state.hoverChanged(run.owner, pose: inside)
        #expect(shapes(run.taken()) == [.hover])
    }

    @Test func hoverDoesNotResumeAtALiftOutsideTheDisplay() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        _ = run.taken()
        run.state.touchEnded(run.owner, touch: finger, pose: pose(0, 100, inside: false))
        #expect(shapes(run.taken()) == [.touch, .out])
        #expect(!run.state.hoverActive)
    }

    @Test func aTouchThatBeginsBesideTheDisplayEndsTheHoverTheGuestHeldWhateverOrderUIKitEndsThem() {
        // The hover is inside, the tip comes down in the letterbox (or at a
        // position that is not a number) and UIKit ends the hover and the
        // touch in either order, the touch by an end or by a cancel: the
        // guest's proximity ends once, with the touch's beginning.
        for position in [pose(0, 200, inside: false), pose(.nan, 100), pose(100, .infinity)] {
            for hoverEndsFirst in [true, false] {
                for cancelled in [false, true] {
                    let name = "position \(position.x),\(position.y), hover first \(hoverEndsFirst), cancelled \(cancelled)"
                    let run = Run()
                    run.state.hoverChanged(run.owner, pose: pose(100, 100))
                    #expect(shapes(run.taken()) == [.hover], "\(name)")
                    run.state.touchBegan(run.owner, touch: finger, pose: position)
                    #expect(shapes(run.taken()) == [.out], "\(name): the hover went on after the touch began")
                    func endHover() { run.state.hoverEnded(run.owner) }
                    func endTouch() {
                        if cancelled {
                            run.state.touchCancelled(run.owner, touch: finger)
                        } else {
                            run.state.touchEnded(run.owner, touch: finger, pose: position)
                        }
                    }
                    if hoverEndsFirst {
                        endHover()
                        endTouch()
                    } else {
                        endTouch()
                        endHover()
                    }
                    #expect(run.taken().isEmpty, "\(name): a second proximity out")
                    #expect(run.state.phase == .out, "\(name)")
                    #expect(!run.state.hoverActive, "\(name)")
                    // The Pencil is usable again.
                    run.state.hoverChanged(run.owner, pose: pose(100, 100))
                    #expect(shapes(run.taken()) == [.hover], "\(name)")
                }
            }
        }
    }

    @Test func aTouchThatBeginsWithNoPositionEndsTheHoverAndItsLaterSamplesAreItsOwn() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        _ = run.taken()
        run.state.touchBegan(run.owner, touch: finger, pose: nil)
        #expect(shapes(run.taken()) == [.out], "the hover went on after the touch began")
        run.state.hoverEnded(run.owner)
        #expect(run.taken().isEmpty, "a second proximity out")
        // The touch is tracked: its first position over the display is a stroke.
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(100, 100)])
        #expect(shapes(run.taken()) == [.touch])
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [.out])
        #expect(run.state.phase == .out)
    }

    @Test func aHoverThatContinuesAfterATouchBesideTheDisplayEntersAgainWithTheNextChange() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.touchBegan(run.owner, touch: finger, pose: pose(0, 200, inside: false))
        run.state.touchEnded(run.owner, touch: finger, pose: pose(0, 200, inside: false))
        _ = run.taken()
        #expect(!run.state.hoverActive) // The letterbox ended proximity; a fresh callback can enter.
        run.state.hoverChanged(run.owner, pose: pose(120, 100))
        #expect(shapes(run.taken()) == [.hover])
    }

    @Test(arguments: [false, true])
    func anOutsideTouchCannotLeaveHoverForTheNextStroke(endsOutside: Bool) {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.touchBegan(run.owner, touch: finger, pose: pose(0, 200, inside: false))
        #expect(shapes(run.taken()) == [.hover, .out])
        if endsOutside {
            run.state.touchEnded(run.owner, touch: finger, pose: pose(0, 200, inside: false))
            run.state.touchBegan(run.owner, touch: finger, pose: pose(120, 100))
        } else {
            run.state.touchMoved(run.owner, touch: finger, poses: [pose(120, 100)])
        }
        run.state.touchEnded(run.owner, touch: finger, pose: pose(120, 100))
        #expect(shapes(run.taken()) == [.touch, .out])
        run.state.hoverChanged(run.owner, pose: pose(120, 100))
        #expect(shapes(run.taken()) == [.hover])
    }

    @Test func aLateHoverInContactIsDroppedAndNotedSoTheLiftGoesToHover() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        _ = run.taken()
        run.state.hoverChanged(run.owner, pose: pose(100, 100, distance: 0.1))
        run.state.hoverChanged(run.owner, pose: pose(103, 100, distance: 0.1))
        #expect(run.taken().isEmpty)
        #expect(run.state.hoverActive)
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [.hover])
    }

    @Test func aHoverEndIsProcessedWhateverTheStateAndNeedsNoPose() {
        let run = Run()
        // In nothing at all.
        run.state.hoverEnded(run.owner)
        #expect(run.taken().isEmpty)
        #expect(!run.state.hoverActive)
        // A hover outside the display has no proximity to clear.
        run.state.hoverChanged(run.owner, pose: pose(32767, 0, inside: false))
        #expect(!run.state.hoverActive)
        run.state.hoverEnded(run.owner)
        #expect(!run.state.hoverActive)
        #expect(run.taken().isEmpty)
    }

    @Test func aPositionThatIsNotFiniteDropsTheSample() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(.nan, 100))
        run.state.hoverEnded(run.owner)
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, .infinity))
        #expect(run.taken().isEmpty)
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(100, 100)])
        // The touch began without a sample, so its first valid one is a new stroke.
        #expect(shapes(run.taken()) == [.touch])
        // A terminal event with a bad point uses the last valid one.
        run.state.touchEnded(run.owner, touch: finger, pose: pose(.nan, .nan))
        let end = run.taken()
        #expect(shapes(end) == [.out])
        #expect(end[0].x == 100 && end[0].y == 100)
    }

    // MARK: The tool

    @Test func aDoubleTapWithTheSettingOnSwitchesTheToolForTheNextEntry() {
        let run = Run()
        run.state.doubleTap(run.owner, action: .application)
        #expect(run.state.eraserMode)
        #expect(run.taken().isEmpty)
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        #expect(run.taken().map(\.eraser) == [true])
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        #expect(run.taken().map(\.eraser) == [true])
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 100))
        #expect(run.taken().map(\.eraser) == [true])
    }

    @Test func aDoubleTapInHoverIsProximityOutThenInWithTheNewTool() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100, distance: 0.3))
        _ = run.taken()
        run.state.doubleTap(run.owner, action: .application)
        let sent = run.taken()
        #expect(shapes(sent) == [.out, Shape(inRange: true, contact: false, eraser: true)])
        #expect(sent[1].x == 100 && sent[1].y == 100)
        #expect(sent[1].distance == 0.3)
        #expect(run.state.phase == .hover)
        // And back.
        run.state.doubleTap(run.owner, action: .application)
        #expect(shapes(run.taken()) == [.out, .hover])
    }

    @Test func aToolToggledInContactChangesAtTheLiftNotBefore() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        _ = run.taken()
        run.state.doubleTap(run.owner, action: .application)
        #expect(run.taken().isEmpty)
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(110, 100)])
        #expect(run.taken().map(\.eraser) == [false])
        // The lift ends the stroke with the old tool, then enters with the new.
        run.state.touchEnded(run.owner, touch: finger, pose: pose(110, 100))
        #expect(shapes(run.taken()) == [.out, Shape(inRange: true, contact: false, eraser: true)])
        #expect(run.state.phase == .hover)
    }

    @Test func aToolToggledInContactWithNoHoverLiftsToNothing() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        _ = run.taken()
        run.state.doubleTap(run.owner, action: .application)
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [.out])
        run.state.touchBegan(run.owner, touch: other, pose: pose(100, 100))
        #expect(run.taken().map(\.eraser) == [true])
    }

    @Test func twoDoubleTapsInOneStrokeChangeNothing() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        _ = run.taken()
        run.state.doubleTap(run.owner, action: .application)
        run.state.doubleTap(run.owner, action: .application)
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [.hover])
    }

    @Test func aDoubleTapWithTheSettingOffChangesNothing() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        _ = run.taken()
        run.state.doubleTap(run.owner, action: .ignore)
        run.state.doubleTap(run.owner, action: .systemShortcut)
        #expect(!run.state.eraserMode)
        #expect(run.taken().isEmpty)
    }

    // MARK: The button

    @Test func aSqueezeHoldsTheButtonInHoverAndInContact() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        _ = run.taken()
        run.state.squeeze(run.owner, phase: .began, action: .application)
        #expect(run.taken().map(\.button) == [true])
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        #expect(run.taken().map(\.button) == [true])
        run.state.squeeze(run.owner, phase: .ended, action: .application)
        let released = run.taken()
        #expect(released.map(\.button) == [false])
        #expect(released[0].contact)
        run.state.touchEnded(run.owner, touch: finger, pose: pose(100, 100))
        #expect(run.taken().map(\.button) == [false])
    }

    @Test func aSqueezeBeforeEntryIsKeptAndSentOnEntry() {
        let run = Run()
        run.state.squeeze(run.owner, phase: .began, action: .application)
        #expect(run.taken().isEmpty)
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        #expect(run.taken().map(\.button) == [true])
    }

    @Test func aCancelledSqueezeIsARelease() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.squeeze(run.owner, phase: .began, action: .application)
        _ = run.taken()
        run.state.squeeze(run.owner, phase: .changed, action: .application)
        #expect(run.taken().isEmpty)
        run.state.squeeze(run.owner, phase: .cancelled, action: .application)
        #expect(run.taken().map(\.button) == [false])
        #expect(!run.state.button)
    }

    @Test func aSqueezeWithTheSettingOffDoesNothingIncludingARunSystemShortcut() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        _ = run.taken()
        run.state.squeeze(run.owner, phase: .began, action: .ignore)
        run.state.squeeze(run.owner, phase: .began, action: .systemShortcut)
        #expect(run.taken().isEmpty)
        #expect(!run.state.button)
    }

    @Test func aSqueezeThatEndsAfterTheSettingTurnedOffStillReleases() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.squeeze(run.owner, phase: .began, action: .application)
        _ = run.taken()
        run.state.squeeze(run.owner, phase: .ended, action: .ignore)
        #expect(run.taken().map(\.button) == [false])
    }

    @Test func aSqueezeHeldAcrossAForcedReleaseStaysReleasedUntilTheNextBegins() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.squeeze(run.owner, phase: .began, action: .application)
        _ = run.taken()
        run.state.release()
        #expect(!run.state.button)
        _ = run.taken()
        // UIKit still holds the squeeze: its end is nothing, and so is a late hover's button.
        run.state.squeeze(run.owner, phase: .ended, action: .application)
        #expect(run.taken().isEmpty)
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        #expect(run.taken().map(\.button) == [false])
        run.state.squeeze(run.owner, phase: .began, action: .application)
        #expect(run.taken().map(\.button) == [true])
    }

    // MARK: The force

    @Test func theForceIsTheFractionOfTheMaximum() {
        let run = Run()
        run.state.touchBegan(
            run.owner, touch: finger,
            pose: GuestStylusPose(x: 1, y: 1, force: 2, maximumForce: 4))
        let sent = run.taken()
        #expect(sent[0].force == 0.5)
        #expect(!sent[0].noForce)
    }

    @Test func aMaximumThatIsNotPositiveOrNotFiniteIsAnUnknownForce() {
        for maximum in [0.0, -1.0, .nan, .infinity] {
            let run = Run()
            run.state.touchBegan(
                run.owner, touch: finger, pose: GuestStylusPose(x: 1, y: 1, force: 1, maximumForce: maximum))
            #expect(run.taken().map(\.noForce) == [true])
        }
        let run = Run()
        run.state.touchBegan(
            run.owner, touch: finger, pose: GuestStylusPose(x: 1, y: 1, force: .nan, maximumForce: 1))
        #expect(run.taken().map(\.noForce) == [true])
    }

    @Test func aForceOfExactlyZeroIsUnknownUntilANonZeroOneHasBeenSeenInTheRun() {
        let run = Run()
        run.state.touchBegan(
            run.owner, touch: finger, pose: GuestStylusPose(x: 1, y: 1, force: 0, maximumForce: 1))
        run.state.touchMoved(
            run.owner, touch: finger, poses: [GuestStylusPose(x: 2, y: 1, force: 0, maximumForce: 1)])
        #expect(run.taken().map(\.noForce) == [true, true])
        // A sensor that reports: from the first non-zero force on, 0 is a light touch.
        run.state.touchMoved(
            run.owner, touch: finger, poses: [GuestStylusPose(x: 3, y: 1, force: 0.1, maximumForce: 1)])
        run.state.touchMoved(
            run.owner, touch: finger, poses: [GuestStylusPose(x: 4, y: 1, force: 0, maximumForce: 1)])
        let later = run.taken()
        #expect(later.map(\.noForce) == [false, false])
        #expect(later.map(\.force) == [0.1, 0])
        // A new run is as unknowing as the first.
        run.state.runBegan()
        _ = run.taken()
        run.state.touchBegan(
            run.owner, touch: other, pose: GuestStylusPose(x: 1, y: 1, force: 0, maximumForce: 1))
        #expect(run.taken().map(\.noForce) == [true])
    }

    @Test func aForceAboveTheMaximumIsTheMaximum() {
        let run = Run()
        run.state.touchBegan(
            run.owner, touch: finger, pose: GuestStylusPose(x: 1, y: 1, force: 9, maximumForce: 4))
        #expect(run.taken().map(\.force) == [1])
    }

    // MARK: U6, ownership and forced releases

    @Test func aForcedReleaseInContactSendsTheNeutralReportAndDropsTheTouchesLaterSamples() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        _ = run.taken()
        let before = run.state.generation
        run.state.release()
        #expect(shapes(run.taken()) == [.out])
        #expect(run.state.phase == .out)
        #expect(run.state.generation == before + 1)
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(110, 200)])
        run.state.touchEnded(run.owner, touch: finger, pose: pose(110, 200))
        #expect(run.taken().isEmpty)
        // The next touch is a fresh stroke.
        run.state.touchBegan(run.owner, touch: other, pose: pose(300, 300))
        #expect(shapes(run.taken()) == [.touch])
    }

    @Test func aForcedReleaseInHoverSendsTheNeutralReportAndLateHoverCallbacksStartAFreshEntry() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        _ = run.taken()
        run.state.release()
        #expect(shapes(run.taken()) == [.out])
        #expect(!run.state.hoverActive)
        run.state.hoverChanged(run.owner, pose: pose(101, 100))
        #expect(shapes(run.taken()) == [.hover])
    }

    @Test func aForcedReleaseFromNothingSendsNothing() {
        let run = Run()
        run.state.release()
        #expect(run.taken().isEmpty)
    }

    @Test func aForcedReleaseClearsTheButtonTheHoverNoteAndKeepsTheToolMode() {
        let run = Run()
        run.state.doubleTap(run.owner, action: .application)
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.squeeze(run.owner, phase: .began, action: .application)
        _ = run.taken()
        run.state.release()
        let sent = run.taken()
        #expect(shapes(sent) == [.out])
        #expect(!run.state.button && !run.state.hoverActive)
        #expect(run.state.eraserMode)
        // The latch is gone: the next touch takes the mode, and no hover remains after its lift.
        run.state.touchBegan(run.owner, touch: other, pose: pose(100, 100))
        run.state.touchEnded(run.owner, touch: other, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [Shape(inRange: true, contact: true, eraser: true), .out])
    }

    @Test func aViewThatLeavesItsWindowReleasesWithTheOwnersToken() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        _ = run.taken()
        run.state.release(run.owner)
        #expect(shapes(run.taken()) == [.out])
    }

    @Test func attachingTransfersOwnershipOnceAndReleasesTheOldOwnersState() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        _ = run.taken()
        let next = run.state.attach()
        #expect(shapes(run.taken()) == [.out])
        // Every call from the retired owner is rejected.
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(110, 200)])
        run.state.touchEnded(run.owner, touch: finger, pose: pose(110, 200))
        run.state.hoverChanged(run.owner, pose: pose(110, 200))
        run.state.hoverEnded(run.owner)
        run.state.doubleTap(run.owner, action: .application)
        run.state.squeeze(run.owner, phase: .began, action: .application)
        run.state.touchBegan(run.owner, touch: other, pose: pose(1, 1))
        run.state.release(run.owner)
        run.state.retire(run.owner)
        #expect(run.taken().isEmpty)
        #expect(!run.state.eraserMode && !run.state.button)
        // The new owner is whole.
        run.state.touchBegan(next, touch: other, pose: pose(300, 300))
        #expect(shapes(run.taken()) == [.touch])
    }

    @Test func aRetiringViewCannotLiftTheNewViewsStroke() {
        // The new view attaches before the old one is taken apart: the lifetimes overlap.
        let run = Run()
        let newOwner = run.state.attach()
        run.state.touchBegan(newOwner, touch: other, pose: pose(300, 300))
        _ = run.taken()
        run.state.retire(run.owner)
        run.state.release(run.owner)
        #expect(run.taken().isEmpty)
        #expect(run.state.phase == .contact)
        // And the new owner's retiring ends its stroke, once.
        run.state.retire(newOwner)
        #expect(shapes(run.taken()) == [.out])
        run.state.retire(newOwner)
        #expect(run.taken().isEmpty)
    }

    @Test func aRetiredOwnerLeavesTheStateWithoutOne() {
        let run = Run()
        run.state.retire(run.owner)
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        #expect(run.taken().isEmpty)
    }

    @Test func aTouchThatWasLiveWhenTheOwnerChangedIsNotTheNewOwnersEvenIfItsIdentityComesBack() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        let newOwner = run.state.attach()
        _ = run.taken()
        // The new view never saw the touch begin: its moves are nobody's.
        run.state.touchMoved(newOwner, touch: finger, poses: [pose(120, 200)])
        #expect(run.taken().isEmpty)
    }

    @Test func goingInactiveIsAForcedReleaseAndNothingIsSentWhileInactive() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        _ = run.taken()
        run.state.isActive = false
        #expect(shapes(run.taken()) == [.out])
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        #expect(run.taken().isEmpty)
        run.state.isActive = true
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [.hover])
    }

    // MARK: When the display is open

    @Test func theDisplayIsOpenExactlyWhileEveryTermHolds() {
        for bits in 0..<16 {
            let terms = GuestStylusAdmission(
                runIsLive: bits & 1 != 0, applicationIsActive: bits & 2 != 0, guestIsAwake: bits & 4 != 0,
                heldElsewhere: bits & 8 != 0)
            #expect(terms.isOpen == (bits == 7), "terms \(bits)")
        }
    }

    @Test func aStrokeDrawnWhileTheGuestIsStillResumingIsNotBegunAndTheNextOneIs() {
        func open(awake: Bool, active: Bool = true) -> Bool {
            GuestStylusAdmission(
                runIsLive: true, applicationIsActive: active, guestIsAwake: awake, heldElsewhere: false
            ).isOpen
        }
        let run = Run()
        run.state.isActive = open(awake: true)
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        _ = run.taken()
        // The application leaves and returns: the resume has not run yet.
        run.state.isActive = open(awake: true, active: false)
        #expect(shapes(run.taken()) == [.out])
        run.state.isActive = open(awake: false)
        #expect(!run.state.isActive)
        // The person draws and lifts at once: nothing reaches the guest, and
        // UIKit's hover callbacks leave no state behind.
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(110, 100)])
        run.state.touchEnded(run.owner, touch: finger, pose: pose(110, 100))
        run.state.hoverEnded(run.owner)
        #expect(run.taken().isEmpty)
        #expect(run.state.phase == .out)
        // The guest is awake: the next stroke goes through.
        run.state.isActive = open(awake: true)
        run.state.touchBegan(run.owner, touch: other, pose: pose(100, 100))
        run.state.touchEnded(run.owner, touch: other, pose: pose(100, 100))
        #expect(shapes(run.taken()) == [.touch, .out])
    }

    @Test func aHoverChangeThatArrivesAfterTheApplicationResignedIsDropped() {
        let run = Run()
        run.state.hoverChanged(run.owner, pose: pose(100, 100))
        _ = run.taken()
        // The application resigns: the release, then UIKit's late callbacks.
        run.state.isActive = GuestStylusAdmission(
            runIsLive: true, applicationIsActive: false, guestIsAwake: true, heldElsewhere: false
        ).isOpen
        #expect(shapes(run.taken()) == [.out])
        run.state.hoverChanged(run.owner, pose: pose(110, 100))
        run.state.hoverChanged(run.owner, pose: pose(120, 100, distance: 0.2))
        run.state.doubleTap(run.owner, action: .application)
        run.state.squeeze(run.owner, phase: .began, action: .application)
        #expect(run.taken().isEmpty)
        #expect(run.state.phase == .out)
        #expect(!run.state.button)
    }

    @Test func aRunThatBeginsReleasesWhatWasHeld() {
        let run = Run()
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 100))
        _ = run.taken()
        run.state.runBegan()
        #expect(shapes(run.taken()) == [.out])
    }

    // MARK: Invariants

    @Test func everySampleInContactIsInRangeWithOneToolAndNoSampleOutOfRangeHoldsAButton() {
        // A long mixed run: whatever order the events come in, the samples keep the invariants
        // the encoder relies on.
        let run = Run()
        var events: [() -> Void] = []
        let state = run.state
        let owner = run.owner
        events.append { state.hoverChanged(owner, pose: pose(100, 100, distance: 0.5)) }
        events.append { state.touchBegan(owner, touch: finger, pose: pose(100, 100)) }
        events.append { state.doubleTap(owner, action: .application) }
        events.append { state.squeeze(owner, phase: .began, action: .application) }
        events.append { state.touchMoved(owner, touch: finger, poses: [pose(32767, 100, inside: false)]) }
        events.append { state.hoverChanged(owner, pose: pose(50, 50)) }
        events.append { state.touchMoved(owner, touch: finger, poses: [pose(40, 50)]) }
        events.append { state.release() }
        events.append { state.touchEnded(owner, touch: finger, pose: pose(40, 50)) }
        events.append { state.squeeze(owner, phase: .ended, action: .application) }
        events.append { state.hoverEnded(owner) }
        events.append { state.touchBegan(owner, touch: other, pose: pose(7, 7)) }
        events.append { state.touchCancelled(owner, touch: other) }
        for round in 0..<3 {
            for step in events.indices { events[(step + round) % events.count]() }
        }
        state.release()
        let all = run.taken()
        #expect(!all.isEmpty)
        for sample in all {
            if sample.contact { #expect(sample.inRange) }
            if !sample.inRange { #expect(!sample.button && !sample.eraser) }
        }
        #expect(all.last.map { Shape($0) } == .out)
    }
}

// MARK: The lift's own point

/// A lift takes its point as a last contact sample only when the last report
/// went out `liftSampleSpacing` or more before; in the turn of the last report
/// the release is where that report was.
@MainActor
struct GuestStylusLiftSpacingTests {
    /// A stroke whose last report, at 110, went out at time 1 with the clock
    /// stopped, and the time of the lift `gap` seconds after it.
    private func stroke(gap: Double, hovering: Bool = false) -> Run {
        let run = Run()
        run.time.step = 0
        run.time.now = 1
        if hovering { run.state.hoverChanged(run.owner, pose: pose(100, 200, distance: 0.5)) }
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(110, 200)])
        _ = run.taken()
        run.time.now += gap
        return run
    }

    @Test(arguments: [false, true])
    func aLiftInTheTurnOfTheLastReportIsOnlyTheLiftWhereThatReportWas(hovering: Bool) {
        let run = stroke(gap: 0.0001, hovering: hovering)
        run.state.touchEnded(run.owner, touch: finger, pose: pose(120, 205))
        let sent = run.taken()
        #expect(shapes(sent) == [hovering ? .hover : .out], "\(shapes(sent))")
        #expect(sent.map(\.x) == [110] && sent.map(\.y) == [200], "\(sent.map(\.x))")
        #expect(run.state.phase == (hovering ? .hover : .out))
    }

    @Test(arguments: [false, true])
    func aLiftAFrameAfterTheLastReportIsTheSampleAndThenTheLift(hovering: Bool) {
        let run = stroke(gap: 1.0 / 60, hovering: hovering)
        run.state.touchEnded(run.owner, touch: finger, pose: pose(120, 205))
        let sent = run.taken()
        #expect(shapes(sent) == [.touch, hovering ? .hover : .out], "\(shapes(sent))")
        #expect(sent.map(\.x) == [120, 120] && sent.map(\.y) == [205, 205], "\(sent.map(\.x))")
    }

    @Test(arguments: [
        (gap: 0.0039, sample: false),
        (gap: 0.0041, sample: true),
    ])
    func theSpacingIsFourMilliseconds(row: (gap: Double, sample: Bool)) {
        #expect(GuestStylusState.liftSampleSpacing == 0.004)
        let run = stroke(gap: row.gap)
        run.state.touchEnded(run.owner, touch: finger, pose: pose(120, 200))
        #expect(shapes(run.taken()) == (row.sample ? [.touch, .out] : [.out]), "gap \(row.gap)")
    }

    @Test func aReportOfAnyKindCountsAsTheLastReport() {
        // The stroke's last move is a frame old, but a squeeze a moment ago
        // sent the current sample again with the button.
        let run = stroke(gap: 1.0 / 60)
        run.state.squeeze(run.owner, phase: .began, action: .application)
        _ = run.taken()
        run.time.now += 0.0001
        run.state.touchEnded(run.owner, touch: finger, pose: pose(120, 200))
        let sent = run.taken()
        #expect(shapes(sent).map(\.contact) == [false], "\(shapes(sent))")
        #expect(sent.map(\.x) == [110])
    }

    @Test(arguments: [0.005, 0.012])
    func aSendThatStalledBeforeItReturnedIsNotSpacingFromTheNextReport(stall: Double) {
        // The move's send waits `stall` for the runtime's lock before it
        // returns; the lift comes 0.1 ms after that. The guest saw the move
        // when the send returned, so the lift is only the lift.
        let run = Run()
        run.time.step = 0
        run.time.now = 1
        run.state.touchBegan(run.owner, touch: finger, pose: pose(100, 200))
        _ = run.taken()
        run.time.stall = stall
        run.state.touchMoved(run.owner, touch: finger, poses: [pose(110, 200)])
        run.time.stall = 0
        _ = run.taken()
        run.time.now += 0.0001
        run.state.touchEnded(run.owner, touch: finger, pose: pose(120, 205))
        let sent = run.taken()
        #expect(shapes(sent) == [.out], "stall \(stall): \(shapes(sent))")
        #expect(sent.map(\.x) == [110])
    }

    @Test func aCancelAddsNoPointWhateverTheSpacing() {
        for gap in [0.0001, 1.0 / 60] {
            let run = stroke(gap: gap)
            run.state.touchCancelled(run.owner, touch: finger)
            let sent = run.taken()
            #expect(shapes(sent) == [.out], "gap \(gap): \(shapes(sent))")
            #expect(sent.map(\.x) == [110])
        }
    }
}

// MARK: U7, routing

struct GuestStylusRoutingTests {
    @Test func aPencilTouchGoesToTheStylusWhenTheGuestHasOneAndStaysThereToItsEnd() {
        var routing = GuestStylusRouting<Int>()
        #expect(routing.begin(1, isPencil: true, hasStylus: true) == .stylus)
        #expect(routing.follow(1) == .stylus)
        // The guest lost its stylus meanwhile (the view was replaced): the touch stays the stylus's.
        #expect(routing.follow(1) == .stylus)
        routing.finish(1)
        #expect(routing.follow(1) == .other)
    }

    @Test func aPencilTouchOnAGuestWithoutAStylusIsAFinger() {
        var routing = GuestStylusRouting<Int>()
        #expect(routing.begin(1, isPencil: true, hasStylus: false) == .other)
        #expect(routing.follow(1) == .other)
    }

    @Test func everyOtherTouchIsUnchanged() {
        var routing = GuestStylusRouting<Int>()
        #expect(routing.begin(1, isPencil: false, hasStylus: true) == .other)
        #expect(routing.begin(2, isPencil: false, hasStylus: false) == .other)
        #expect(routing.follow(1) == .other && routing.follow(2) == .other)
    }

    @Test func aTouchKeepsItsDestinationWhateverTheGuestHasLater() {
        var routing = GuestStylusRouting<Int>()
        #expect(routing.begin(1, isPencil: true, hasStylus: false) == .other)
        // A stylus appears while the touch is down: it began as a finger and stays one.
        #expect(routing.follow(1) == .other)
        #expect(routing.begin(2, isPencil: true, hasStylus: true) == .stylus)
        #expect(routing.follow(1) == .other)
        #expect(routing.follow(2) == .stylus)
    }

    @Test func aPencilAndFingersTogetherEachGoWhereTheyBegan() {
        var routing = GuestStylusRouting<Int>()
        #expect(routing.begin(10, isPencil: false, hasStylus: true) == .other)
        #expect(routing.begin(11, isPencil: true, hasStylus: true) == .stylus)
        #expect(routing.begin(12, isPencil: false, hasStylus: true) == .other)
        routing.finish(11)
        #expect(routing.follow(10) == .other && routing.follow(11) == .other && routing.follow(12) == .other)
    }
}
