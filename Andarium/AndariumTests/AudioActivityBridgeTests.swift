// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import GuestHostCore
import Testing
@testable import Andarium

/// The runtime's output state as the policy hears it: events are hints, the
/// state is one query away, and the bridge tells the policy what changed since
/// it last did, in the order that makes a sound a sound of a running stream.
@MainActor
struct AudioActivityBridgeTests {
    private static let started = Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED)
    private static let stopped = Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_STOPPED)
    private static let released = Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_RELEASED)
    private static let silent = Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_SILENT)
    private static let sound = Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND)

    @MainActor
    private final class Rig {
        var state: (stream: Int32, silence: Int32)? = (AudioActivityBridgeTests.released, AudioActivityBridgeTests.sound)
        var told: [AudioEvent] = []
        lazy var bridge = AudioActivityBridge(query: { [unowned self] in state }, tell: { [unowned self] in told.append($0) })
    }

    @Test func aStateThatIsTheStartingOneTellsNothing() {
        let rig = Rig()
        rig.bridge.sync()
        #expect(rig.told.isEmpty)
    }

    @Test func aStreamStartingAndStoppingIsToldAsWhatItIsNow() {
        let rig = Rig()
        rig.state = (Self.started, Self.sound)
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted])
        // Told once: a second hint for the same state says nothing.
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted])
        rig.state = (Self.stopped, Self.sound)
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted, .outputStopped])
        rig.state = (Self.released, Self.sound)
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted, .outputStopped, .outputReleased])
    }

    @Test func aStreamThatStartedAndStoppedBeforeTheFirstHintIsToldAsBoth() {
        let rig = Rig()
        // The stream started and stopped again before the main queue ran the
        // first hint: the policy hears the start it missed and the stop, for a
        // stop alone from a stream it never saw run says nothing, and the
        // sound's window after its end would be lost.
        rig.state = (Self.stopped, Self.sound)
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted, .outputStopped])
        // Told once.
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted, .outputStopped])
    }

    @Test func aStopOfAStreamThatTheHostSawRunIsToldAsTheStopAlone() {
        let rig = Rig()
        rig.state = (Self.started, Self.sound)
        rig.bridge.sync()
        rig.state = (Self.stopped, Self.sound)
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted, .outputStopped])
    }

    @Test func silenceFollowsTheStreamSoASoundIsOfARunningStream() {
        let rig = Rig()
        rig.state = (Self.started, Self.silent)
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted, .silence])
        rig.state = (Self.started, Self.sound)
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted, .silence, .sound])
    }

    @Test func aDrainedStreamThatStaysStartedIsToldSilent() {
        let rig = Rig()
        rig.state = (Self.started, Self.sound)
        rig.bridge.sync()
        // The runtime counts the idle time of a started stream as silence: the
        // stream does not change, and the silence is told.
        rig.state = (Self.started, Self.silent)
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted, .silence])
    }

    @Test func aStateThatCannotBeReadTellsNothing() {
        let rig = Rig()
        rig.state = nil
        rig.bridge.sync()
        #expect(rig.told.isEmpty)
    }

    @Test func aNewRunStartsFromNothingAndIsToldWhatItAlreadyHas() {
        let rig = Rig()
        rig.state = (Self.started, Self.sound)
        rig.bridge.sync()
        rig.bridge.reset()
        rig.bridge.sync()
        #expect(rig.told == [.outputStarted, .outputStarted])
    }
}
