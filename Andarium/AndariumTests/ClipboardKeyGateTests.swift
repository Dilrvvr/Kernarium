// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import CoreGraphics
import GuestHostCore
import Testing
import UIKit
@testable import Andarium

/// What the guest's input hands to its sink.
@MainActor
private final class KeySink: GuestHardwareSink {
    private(set) var keys: [GateKey] = []
    func hardwareKey(usage: UInt32, pressed: Bool) { keys.append(GateKey(usage: usage, pressed: pressed)) }
    func hardwarePointer(_ report: PointerReport) {}
    func hardwareMouse(dx: Int32, dy: Int32, buttons: UInt32, wheel: Int32, horizontalWheel: Int32) {}
    func hardwareKeyboardUsed() {}
    func hardwarePointerUsed() {}
}

private struct GateKey: Equatable {
    var usage: UInt32
    var pressed: Bool
}

/// A gate that records what it hears and passes up the V of a Cmd-V.
@MainActor
private final class RecordingGate: GuestKeyGate {
    var heard: [GateKey] = []
    var released = 0
    var pastes = 0
    var responder: [Bool] = []
    var claims = false
    var passes: (UInt32, Bool) -> Bool = { _, _ in false }

    func gateKey(usage: UInt32, pressed: Bool) -> Bool {
        heard.append(GateKey(usage: usage, pressed: pressed))
        return passes(usage, pressed)
    }

    func gateKeysReleased() { released += 1 }
    var gateClaimsPaste: Bool { claims }
    func gatePaste() { pastes += 1 }
    func gateResponderChanged(_ isFirstResponder: Bool) { responder.append(isFirstResponder) }
}

private let command: UInt32 = 0xE3
private let letterV: UInt32 = 0x19
private let letterA: UInt32 = 0x04

/// A press of a hardware key, for the view's press methods.
private final class FakeKey: UIKey {
    private let code: UIKeyboardHIDUsage
    init(_ usage: UInt32) {
        code = UIKeyboardHIDUsage(rawValue: Int(usage)) ?? .keyboardErrorUndefined
        super.init()
    }
    required init?(coder: NSCoder) { fatalError("init(coder:) is not used") }
    override var keyCode: UIKeyboardHIDUsage { code }
    override var modifierFlags: UIKeyModifierFlags { [] }
}

private final class FakePress: UIPress {
    private let hardwareKey: FakeKey
    init(_ usage: UInt32) {
        hardwareKey = FakeKey(usage)
        super.init()
    }
    override var key: UIKey? { hardwareKey }
}

/// A view above the display that sees the presses the display passes up.
private final class PressCatcher: UIView {
    var began: [UInt32] = []
    var ended: [UInt32] = []
    override func pressesBegan(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        began += presses.compactMap { $0.key.map { UInt32($0.keyCode.rawValue) } }
    }
    override func pressesEnded(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        ended += presses.compactMap { $0.key.map { UInt32($0.keyCode.rawValue) } }
    }
}

/// The clipboard bridge's place between the hardware keyboard and the guest:
/// the keys go through its gate in order, the V it claims goes up the
/// responder chain to the key command, and without a gate nothing differs.
@MainActor
@Suite(.serialized)
struct ClipboardKeyGateTests {
    private func make(gate: RecordingGate?) -> (GuestHardwareInput, KeySink) {
        let sink = KeySink()
        let input = GuestHardwareInput(clock: { 10 })
        input.sink = sink
        input.isActive = true
        input.gate = gate
        return (input, sink)
    }

    // MARK: The input

    @Test func withoutAGateEveryKeyGoesToTheSinkAndNoneGoesUp() {
        let (input, sink) = make(gate: nil)
        #expect(input.keyDown(usage: command, alphaShift: false) == false)
        #expect(input.keyDown(usage: letterV, alphaShift: false) == false)
        #expect(input.keyUp(usage: letterV) == false)
        #expect(input.keyUp(usage: command) == false)
        #expect(sink.keys == [
            GateKey(usage: command, pressed: true), GateKey(usage: letterV, pressed: true),
            GateKey(usage: letterV, pressed: false), GateKey(usage: command, pressed: false),
        ])
    }

    @Test func aGateHearsEveryKeyInOrderAndTheSinkHearsNone() {
        let gate = RecordingGate()
        let (input, sink) = make(gate: gate)
        input.keyDown(usage: command, alphaShift: false)
        input.keyDown(usage: letterA, alphaShift: false)
        input.keyUp(usage: letterA)
        input.keyUp(usage: command)
        #expect(gate.heard == [
            GateKey(usage: command, pressed: true), GateKey(usage: letterA, pressed: true),
            GateKey(usage: letterA, pressed: false), GateKey(usage: command, pressed: false),
        ])
        #expect(sink.keys.isEmpty, "the gate delivers what Android is to see")
    }

    @Test func theAnswerIsTheGatesForTheKeyItselfAndNothingElse() {
        let gate = RecordingGate()
        gate.passes = { usage, _ in usage == letterV }
        let (input, _) = make(gate: gate)
        #expect(input.keyDown(usage: command, alphaShift: false) == false)
        #expect(input.keyDown(usage: letterV, alphaShift: false) == true)
        #expect(input.keyUp(usage: letterV) == true)
        #expect(input.keyUp(usage: command) == false)
    }

    @Test func aKeyThatIsNoKeyOfTheKeyboardAndAnInactiveInputNeverReachTheGate() {
        let gate = RecordingGate()
        gate.passes = { _, _ in true }
        let (input, _) = make(gate: gate)
        #expect(input.keyDown(usage: 0x03, alphaShift: false) == false)
        input.isActive = false
        #expect(input.keyDown(usage: letterA, alphaShift: false) == false)
        #expect(gate.heard.isEmpty)
    }

    @Test func liftingTheKeysTellsTheGateOnceAndLeavesTheGuestToIt() {
        let gate = RecordingGate()
        let (input, sink) = make(gate: gate)
        input.keyDown(usage: command, alphaShift: false)
        input.keyDown(usage: letterA, alphaShift: false)
        gate.heard.removeAll()
        input.releaseKeys()
        #expect(gate.released == 1)
        #expect(gate.heard.isEmpty, "the gate decides what Android sees of a lift")
        #expect(sink.keys.isEmpty)
        // The input holds no key now: a second lift finds none, and still tells the gate.
        input.releaseKeys()
        #expect(gate.released == 2)
    }

    @Test func withoutAGateLiftingTheKeysReleasesThemToTheSink() {
        let (input, sink) = make(gate: nil)
        input.keyDown(usage: command, alphaShift: false)
        input.keyDown(usage: letterA, alphaShift: false)
        input.releaseKeys()
        #expect(sink.keys.suffix(2) == [GateKey(usage: letterA, pressed: false), GateKey(usage: command, pressed: false)])
    }

    // MARK: The view

    private func makeView(_ input: GuestHardwareInput) -> (GuestMetalView, PressCatcher) {
        let catcher = PressCatcher(frame: CGRect(x: 0, y: 0, width: 200, height: 100))
        let view = GuestMetalView(frame: catcher.bounds, device: nil)
        view.hardwareInput = input
        catcher.addSubview(view)
        return (view, catcher)
    }

    @Test func theVThatTheGatePassesGoesUpTheResponderChainAndNothingElseDoes() {
        let gate = RecordingGate()
        gate.passes = { usage, _ in usage == letterV }
        let (input, _) = make(gate: gate)
        let (view, catcher) = makeView(input)
        view.pressesBegan([FakePress(command), FakePress(letterV)], with: nil)
        #expect(catcher.began == [letterV])
        #expect(gate.heard.map(\.usage).contains(command))
        view.pressesEnded([FakePress(letterV), FakePress(command)], with: nil)
        #expect(catcher.ended == [letterV])
    }

    @Test func withoutAGateNoPressGoesUp() {
        let (input, sink) = make(gate: nil)
        let (view, catcher) = makeView(input)
        view.pressesBegan([FakePress(command), FakePress(letterV)], with: nil)
        view.pressesEnded([FakePress(letterV), FakePress(command)], with: nil)
        #expect(catcher.began.isEmpty && catcher.ended.isEmpty)
        #expect(sink.keys.count == 4)
    }

    @Test func theKeyCommandAndPasteExistOnlyWhileTheGateClaimsPaste() throws {
        let gate = RecordingGate()
        let (input, _) = make(gate: gate)
        let (view, _) = makeView(input)
        let paste = #selector(UIResponder.paste(_:))
        func pasteCommands() -> [UIKeyCommand] {
            (view.keyCommands ?? []).filter { $0.action == paste }
        }
        // Not claimed: no command, and the view answers no paste.
        #expect(pasteCommands().isEmpty)
        #expect(!view.canPerformAction(paste, withSender: nil))
        // Claimed: Cmd-V, ahead of the system's own behaviour.
        gate.claims = true
        let key = try #require(pasteCommands().first)
        #expect(key.input == "v")
        #expect(key.modifierFlags == .command)
        #expect(key.wantsPriorityOverSystemBehavior)
        #expect(view.canPerformAction(paste, withSender: nil))
        // Nothing else of the view changed.
        #expect(!view.canPerformAction(#selector(UIResponder.copy(_:)), withSender: nil))
    }

    @Test func aViewWithoutAGateHasNoPaste() {
        let (input, _) = make(gate: nil)
        let (view, _) = makeView(input)
        let paste = #selector(UIResponder.paste(_:))
        #expect((view.keyCommands ?? []).allSatisfy { $0.action != paste })
        #expect(!view.canPerformAction(paste, withSender: nil))
        view.paste(nil)
    }

    @Test func pasteTellsTheGateAndOnlyTheGate() {
        let gate = RecordingGate()
        gate.claims = true
        let (input, sink) = make(gate: gate)
        let (view, _) = makeView(input)
        view.paste(nil)
        #expect(gate.pastes == 1)
        #expect(sink.keys.isEmpty)
    }

    @Test func theKeyboardFocusReachesTheGateBothWaysAndLosingItLiftsTheKeys() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIViewController()
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let gate = RecordingGate()
        let (input, _) = make(gate: gate)
        let view = GuestMetalView(frame: controller.view.bounds, device: nil)
        view.hardwareInput = input
        controller.view.addSubview(view)
        view.setHardwareFocus(true)
        for _ in 0..<100 where !view.isFirstResponder { try await Task.sleep(for: .milliseconds(20)) }
        #expect(view.isFirstResponder)
        #expect(gate.responder == [true])
        input.keyDown(usage: command, alphaShift: false)
        view.setHardwareFocus(false)
        #expect(gate.responder == [true, false])
        #expect(gate.released >= 1, "keys held when the focus goes are lifted through the gate")
    }
}
