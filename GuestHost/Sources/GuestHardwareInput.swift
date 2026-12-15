// SPDX-License-Identifier: GPL-2.0-or-later

import CoreGraphics
import Foundation
import GuestHostCore

/// Where the hardware keyboard and mouse of a guest view end up. The hosting
/// application implements it: it decides whether the guest has the devices
/// and passes the events to the runtime.
protocol GuestHardwareSink: AnyObject {
    /// A key by its position (a usage on the HID Keyboard/Keypad page).
    func hardwareKey(usage: UInt32, pressed: Bool)
    /// The system pointer over the display, on the touchscreen's range.
    func hardwarePointer(_ report: PointerReport)
    /// The mouse's wheels, in 1/120 of a detent, and (when Android captured
    /// the pointer) its motion and buttons.
    func hardwareMouse(dx: Int32, dy: Int32, buttons: UInt32, wheel: Int32, horizontalWheel: Int32)
    /// A key went down: the person is using a keyboard, whether or not iOS
    /// said so. Called before the key itself reaches the sink.
    func hardwareKeyboardUsed()
    /// The pointer moved over the display, was clicked or scrolled. Called
    /// before the event itself reaches the sink.
    func hardwarePointerUsed()
}

/// What a guest view does with hardware keys and with the system pointer,
/// between UIKit's events and a `GuestHardwareSink`. The view reports what UIKit
/// delivers; this holds the state that decides what goes to the guest: the
/// keys held down, Caps Lock, the pointer's contact and the scroll remainders.
///
/// Nothing is sent while the input is not active (no guest runs, or it is not
/// in front), and going inactive lifts everything that is down.
final class GuestHardwareInput {
    /// How much scrolling UIKit reports makes a detent of the wheel, in
    /// points: a trackpad's two-finger scroll is 1:1 with Android's own
    /// 64 dp to a detent, and a wheel's step is smaller.
    static let continuousPointsPerDetent: Double = 64
    static let discretePointsPerDetent: Double = 20

    weak var sink: (any GuestHardwareSink)?
    /// Between the keys and the sink: the clipboard bridge, while the run has it.
    weak var gate: (any GuestKeyGate)?
    private let clock: () -> Double

    private var keys = HardwareKeyboardState()
    private var capsLock = CapsLockReconciler()
    private var pointer = GuestPointerTracker()
    private var continuousScroll = ScrollAccumulator(pointsPerDetent: continuousPointsPerDetent)
    private var discreteScroll = ScrollAccumulator(pointsPerDetent: discretePointsPerDetent)
    private var lastHover: CGPoint?

    init(clock: @escaping () -> Double = { MonotonicClock.continuousSeconds() }) {
        self.clock = clock
    }

    /// The guest runs and is in front. Keys and the pointer reach it only
    /// then; leaving lifts every key and button and ends the pointer's contact.
    var isActive = false {
        didSet {
            guard isActive != oldValue else { return }
            hidesSystemPointerDidChange?()
            if !isActive {
                lastPosition = nil
                releaseAll()
            }
        }
    }

    /// Called when `hidesSystemPointer` may have changed, so the view can ask
    /// UIKit for the pointer's style again.
    var hidesSystemPointerDidChange: (() -> Void)?
    /// The view that set `hidesSystemPointerDidChange`, so that a view that
    /// lets go of the input does not clear the one that took it over.
    weak var pointerStyleOwner: AnyObject?

    /// The pointer of a mouse goes to the guest's mouse (the system's pointer
    /// clicks are not touches), and the system's own pointer is hidden over
    /// the display, since Android draws its cursor. The application sets it
    /// only once the guest has registered its mouse: until then the pointer's
    /// clicks are the touchscreen's, as they are with no mouse at all.
    var routesPointer = false {
        didSet {
            guard routesPointer != oldValue else { return }
            hidesSystemPointerDidChange?()
            if !routesPointer {
                releasePointer()
                if !watchesPointer { lastPosition = nil }
            } else if routesMouse {
                // The guest sees the pointer where it is before the first
                // button or wheel step it hears of.
                send(pointer.hover(lastPosition))
            }
        }
    }

    /// A mouse is there for the guest, but the guest has not registered it:
    /// the pointer's events stay the touchscreen's, and what the person does
    /// with it over the display still counts as using the mouse, which is what
    /// plugs it. The application turns `routesPointer` on before it turns this
    /// off, so the position kept here reaches the guest.
    var watchesPointer = false {
        didSet {
            guard watchesPointer != oldValue else { return }
            if !watchesPointer, !routesPointer { lastPosition = nil }
        }
    }
    /// Where the system pointer last hovered over the view, while a mouse is
    /// there (nil: it left, or it is not over the display).
    private var lastPosition: GuestPointerMapping.Position?

    /// Android captured the pointer: the pointer, its buttons and the scroll
    /// reach the guest as the mouse's raw motion and buttons from another
    /// source, so none of them goes through here.
    var capturing = false {
        didSet {
            guard capturing, !oldValue else { return }
            hoverInside = pointer.inRange
            releasePointer()
        }
    }

    /// Whether the system's pointer hovers over the display, which decides
    /// whether raw motion reaches the guest when iOS refused the pointer lock.
    /// While Android has the pointer UIKit still says where it hovers, and the
    /// guest hears nothing of it.
    var pointerIsOverDisplay: Bool { capturing ? hoverInside : pointer.inRange }
    private var hoverInside = false

    /// A released lock lets the system draw the pointer while hover and
    /// buttons still route through the guest's hardware input.
    var keepsSystemPointerVisible = false {
        didSet {
            if keepsSystemPointerVisible != oldValue { hidesSystemPointerDidChange?() }
        }
    }

    var hidesSystemPointer: Bool { isActive && routesPointer && !keepsSystemPointerVisible }

    /// The mouse is the guest's for the events UIKit delivers.
    private var routesMouse: Bool { isActive && routesPointer && !capturing }

    // MARK: Keys

    /// A key went down. `alphaShift` is iOS's Caps Lock state. Answers whether
    /// the press goes on up the responder chain (a V that a gate took, to run
    /// the Cmd-V key command).
    @discardableResult
    func keyDown(usage: UInt32, alphaShift: Bool) -> Bool {
        guard isActive, HardwareKeyboardState.usages.contains(usage) else { return false }
        sink?.hardwareKeyboardUsed()
        let now = clock()
        if usage == HardwareKeyboardState.capsLockUsage {
            capsLock.capsLockKeyForwarded(at: now)
        } else if capsLock.reconcile(alphaShift: alphaShift, at: now) {
            // Android's Caps Lock was not iOS's: tap it before this key.
            sink?.hardwareKey(usage: HardwareKeyboardState.capsLockUsage, pressed: true)
            sink?.hardwareKey(usage: HardwareKeyboardState.capsLockUsage, pressed: false)
        }
        return send(keys.press(usage), passing: usage)
    }

    /// A key came up. Answers whether the release goes on up the responder
    /// chain, as its press did.
    @discardableResult
    func keyUp(usage: UInt32) -> Bool {
        send(keys.release(usage), passing: usage)
    }

    /// Lifts every key that is down. A gate hears that no key is down, which
    /// is what it needs to let go of what it holds.
    func releaseKeys() {
        let events = keys.releaseAll()
        if let gate {
            gate.gateKeysReleased()
        } else {
            send(events)
        }
    }

    /// Android's Caps Lock light changed.
    func androidCapsLock(lit: Bool) {
        capsLock.androidLight(lit)
    }

    /// The keyboard was plugged anew, so Android's Caps Lock starts off.
    func keyboardPlugged() {
        capsLock.keyboardPlugged()
    }

    private func send(_ events: [HardwareKeyEvent]) {
        for event in events { sink?.hardwareKey(usage: event.usage, pressed: event.pressed) }
    }

    /// The events of one key through the gate, or to the sink. Answers what
    /// the gate said of `usage`'s own event.
    private func send(_ events: [HardwareKeyEvent], passing usage: UInt32) -> Bool {
        guard let gate else {
            send(events)
            return false
        }
        var passes = false
        for event in events {
            let up = gate.gateKey(usage: event.usage, pressed: event.pressed)
            if event.usage == usage { passes = up }
        }
        return passes
    }

    // MARK: Pointer

    /// The system pointer hovers over the view (nil: it left), at `position`
    /// on the display. `point` is where it is in the view, which says whether
    /// it moved.
    func hover(_ position: GuestPointerMapping.Position?, at point: CGPoint?, beginning: Bool) {
        if capturing, isActive, routesPointer {
            hoverInside = position?.inside ?? false
            return
        }
        guard isActive, routesPointer || watchesPointer else { return }
        lastPosition = position
        if let point {
            // A hover that starts without the pointer having moved, as the
            // Simulator makes at the view's centre, is not the pointer's.
            if !beginning, let lastHover, lastHover != point { sink?.hardwarePointerUsed() }
            lastHover = point
        } else {
            lastHover = nil
        }
        guard routesMouse else { return }
        send(pointer.hover(position))
    }

    /// A touch of the pointer's buttons, with the buttons down in its event.
    func pointerTouch(_ phase: GuestPointerTracker.Phase, at position: GuestPointerMapping.Position?, buttons: UInt32) {
        guard routesMouse else { return }
        if phase == .began { sink?.hardwarePointerUsed() }
        send(pointer.touch(phase, at: position, buttons: buttons))
    }

    /// A touch of the pointer's buttons began that the guest's mouse does not
    /// take, because the guest has not registered it: it goes to the
    /// touchscreen as a finger's, and is still the person using the mouse.
    func pointerTouchBeganUnrouted() {
        guard isActive, watchesPointer else { return }
        sink?.hardwarePointerUsed()
    }

    /// A scroll gesture reported `translation` since its last report.
    func scroll(translation: CGPoint, continuous: Bool, beginning: Bool) {
        guard routesMouse else {
            // Not the guest's yet: scrolling is still the person using the
            // mouse.
            if isActive, watchesPointer, translation != .zero { sink?.hardwarePointerUsed() }
            return
        }
        if beginning {
            continuousScroll.reset()
            discreteScroll.reset()
        }
        let steps: (wheel: Int32, horizontalWheel: Int32)
        if continuous {
            steps = continuousScroll.add(translationX: translation.x, translationY: translation.y)
        } else {
            steps = discreteScroll.add(translationX: translation.x, translationY: translation.y)
        }
        guard steps.wheel != 0 || steps.horizontalWheel != 0 else { return }
        sink?.hardwarePointerUsed()
        // The buttons are the pointer's: the mouse reports none of its own
        // until Android captures the pointer.
        sink?.hardwareMouse(dx: 0, dy: 0, buttons: 0, wheel: steps.wheel, horizontalWheel: steps.horizontalWheel)
    }

    /// Ends the pointer's contact and lifts its buttons.
    func releasePointer() {
        lastHover = nil
        continuousScroll.reset()
        discreteScroll.reset()
        send(pointer.leave())
    }

    private func send(_ reports: [PointerReport]) {
        for report in reports { sink?.hardwarePointer(report) }
    }

    /// Lifts everything: the keys, the pointer's buttons and its contact.
    func releaseAll() {
        releaseKeys()
        releasePointer()
    }
}
