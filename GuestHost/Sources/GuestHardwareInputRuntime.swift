// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GameController
import GuestHostCore

// MARK: The runtime's end

/// The guest's hardware keyboard and mouse as the runtime offers them
/// (`kernarium_runtime_set_input_connected` and the entries after it). A fake
/// stands in for the runtime in the tests.
@MainActor
protocol HardwareInputRuntime: AnyObject {
    /// Plugs or unplugs the keyboard or the mouse; true when the runtime took
    /// the request, which it does not between runs.
    func setConnected(_ device: HardwareInputDevice, _ connected: Bool) -> Bool
    func sendKey(usage: UInt32, pressed: Bool)
    func sendPointer(_ report: PointerReport)
    func sendMouse(dx: Int32, dy: Int32, buttons: UInt32, wheel: Int32, horizontalWheel: Int32)
    /// What the guest tells the host: the keyboard's lights and a capture of the
    /// pointer. The handler is called on the main actor.
    func setStatusHandler(_ handler: (@MainActor (HardwareInputStatus, Bool) -> Void)?)
}

enum HardwareInputDevice: Equatable, Sendable {
    case keyboard, mouse
}

enum HardwareInputStatus: Equatable, Sendable {
    case numLock, capsLock, scrollLock, pointerCapture
    /// The guest registered its keyboard, or its pointer (the mouse and the
    /// absolute pointer both), or lost it: the guest has the device only from
    /// then on, and a kernel without the hot-plug topic never says it.
    case keyboardRegistered, pointerRegistered
}

/// The loader's entries, the runtime of the device application.
@MainActor
final class LoaderHardwareInputRuntime: HardwareInputRuntime {
    func setConnected(_ device: HardwareInputDevice, _ connected: Bool) -> Bool {
        let number = switch device {
        case .keyboard: Int32(KERNARIUM_RUNTIME_INPUT_KEYBOARD)
        case .mouse: Int32(KERNARIUM_RUNTIME_INPUT_MOUSE)
        }
        return kernarium_runtime_loader_set_input_connected(number, connected) == 0
    }

    func sendKey(usage: UInt32, pressed: Bool) {
        _ = kernarium_runtime_loader_send_keyboard_usage(usage, pressed)
    }

    func sendPointer(_ report: PointerReport) {
        _ = kernarium_runtime_loader_send_pointer(report.x, report.y, report.buttons, report.inRange)
    }

    func sendMouse(dx: Int32, dy: Int32, buttons: UInt32, wheel: Int32, horizontalWheel: Int32) {
        _ = kernarium_runtime_loader_send_mouse(dx, dy, buttons, wheel, horizontalWheel)
    }

    func setStatusHandler(_ handler: (@MainActor (HardwareInputStatus, Bool) -> Void)?) {
        guard let handler else {
            kernarium_runtime_loader_set_input_status_handler(nil)
            return
        }
        // The loader delivers on the main queue, in the order the runtime
        // published.
        kernarium_runtime_loader_set_input_status_handler { status, on in
            let known: HardwareInputStatus
            switch Int(status) {
            case KERNARIUM_RUNTIME_INPUT_STATUS_NUM_LOCK: known = .numLock
            case KERNARIUM_RUNTIME_INPUT_STATUS_CAPS_LOCK: known = .capsLock
            case KERNARIUM_RUNTIME_INPUT_STATUS_SCROLL_LOCK: known = .scrollLock
            case KERNARIUM_RUNTIME_INPUT_STATUS_POINTER_CAPTURE: known = .pointerCapture
            case KERNARIUM_RUNTIME_INPUT_STATUS_KEYBOARD_REGISTERED: known = .keyboardRegistered
            case KERNARIUM_RUNTIME_INPUT_STATUS_POINTER_REGISTERED: known = .pointerRegistered
            default: return
            }
            MainActor.assumeIsolated { handler(known, on) }
        }
    }
}

// MARK: iOS's end

/// Which keyboards and mice iOS says are attached.
@MainActor
protocol HardwarePresence: AnyObject {
    var keyboardConnected: Bool { get }
    var mouseConnected: Bool { get }
    /// Called when either changes.
    var changed: (@MainActor () -> Void)? { get set }
    func start()
    func stop()
}

/// What the system's mouse reports raw, under the pointer lock and when the
/// lock is refused: motion in units of the mouse, the buttons that are down
/// and the scroll.
enum RawMouseEvent: Equatable {
    case moved(dx: Double, dy: Double)
    case buttons(UInt32)
    case scrolled(x: Double, y: Double)
}

@MainActor
protocol RawMouseSource: AnyObject {
    func startRaw(_ handler: @escaping @MainActor (RawMouseEvent) -> Void)
    func stopRaw()
}

/// Game Controller's keyboard and mouse. Its mouse is the one that reports
/// raw motion, unaffected by the pointer speed the person chose and still
/// reported while the pointer is locked.
@MainActor
final class GameControllerHardware: HardwarePresence, RawMouseSource {
    var changed: (@MainActor () -> Void)?
    private let center: NotificationCenter
    private var observers: [NSObjectProtocol] = []
    private var rawHandler: (@MainActor (RawMouseEvent) -> Void)?
    private var buttons: UInt32 = 0

    init(center: NotificationCenter = .default) {
        self.center = center
    }

    var keyboardConnected: Bool { GCKeyboard.coalesced != nil }
    var mouseConnected: Bool { !GCMouse.mice().isEmpty }

    func start() {
        guard observers.isEmpty else { return }
        let names: [Notification.Name] = [
            .GCKeyboardDidConnect, .GCKeyboardDidDisconnect, .GCMouseDidConnect, .GCMouseDidDisconnect,
        ]
        observers = names.map { name in
            center.addObserver(forName: name, object: nil, queue: .main) { [weak self] note in
                MainActor.assumeIsolated {
                    guard let self else { return }
                    if name == .GCMouseDidConnect, let mouse = note.object as? GCMouse { self.attach(mouse) }
                    self.changed?()
                }
            }
        }
    }

    func stop() {
        for observer in observers { center.removeObserver(observer) }
        observers = []
    }

    func startRaw(_ handler: @escaping @MainActor (RawMouseEvent) -> Void) {
        rawHandler = handler
        buttons = 0
        for mouse in GCMouse.mice() { attach(mouse) }
    }

    func stopRaw() {
        rawHandler = nil
        for mouse in GCMouse.mice() { detach(mouse) }
    }

    private func attach(_ mouse: GCMouse) {
        guard rawHandler != nil, let input = mouse.mouseInput else { return }
        input.mouseMovedHandler = { [weak self] _, dx, dy in
            MainActor.assumeIsolated { self?.rawHandler?(.moved(dx: Double(dx), dy: Double(dy))) }
        }
        input.scroll.valueChangedHandler = { [weak self] _, x, y in
            MainActor.assumeIsolated { self?.rawHandler?(.scrolled(x: Double(x), y: Double(y))) }
        }
        bind(input.leftButton, HardwareButtons.primary)
        if let right = input.rightButton { bind(right, HardwareButtons.secondary) }
        if let middle = input.middleButton { bind(middle, HardwareButtons.middle) }
        // The extra buttons are Back and then Forward, in the order the
        // system lists them.
        let extra = [HardwareButtons.back, HardwareButtons.forward]
        for (button, bit) in zip(input.auxiliaryButtons ?? [], extra) { bind(button, bit) }
    }

    private func detach(_ mouse: GCMouse) {
        guard let input = mouse.mouseInput else { return }
        input.mouseMovedHandler = nil
        input.scroll.valueChangedHandler = nil
        input.leftButton.pressedChangedHandler = nil
        input.rightButton?.pressedChangedHandler = nil
        input.middleButton?.pressedChangedHandler = nil
        for button in input.auxiliaryButtons ?? [] { button.pressedChangedHandler = nil }
    }

    private func bind(_ button: GCControllerButtonInput, _ bit: UInt32) {
        button.pressedChangedHandler = { [weak self] _, _, pressed in
            MainActor.assumeIsolated {
                guard let self else { return }
                if pressed { self.buttons |= bit } else { self.buttons &= ~bit }
                self.rawHandler?(.buttons(self.buttons))
            }
        }
    }
}
