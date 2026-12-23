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

    @Test func aSecondShortSoundAfterAStopTheHostHeardIsHeardToo() {
        let rig = Rig()
        rig.state = (Self.started, Self.sound)
        rig.bridge.sync(hint: Self.started)
        rig.state = (Self.stopped, Self.sound)
        rig.bridge.sync(hint: Self.stopped)
        #expect(rig.told == [.outputStarted, .outputStopped])
        // A second sound started and stopped before the main queue ran either
        // hint: the state reads as before, and the start's hint says that
        // there was a sound, whose window would otherwise be lost.
        rig.bridge.sync(hint: Self.started)
        rig.bridge.sync(hint: Self.stopped)
        #expect(rig.told == [.outputStarted, .outputStopped, .outputStarted, .outputStopped])
    }

    @Test func aShortSoundThatWasReleasedToo() {
        // After a release the host heard, and as the first sound of a run.
        for heard in [true, false] {
            let rig = Rig()
            if heard {
                rig.state = (Self.started, Self.sound)
                rig.bridge.sync(hint: Self.started)
                rig.state = (Self.released, Self.sound)
                rig.bridge.sync(hint: Self.released)
            }
            let before = rig.told
            rig.bridge.sync(hint: Self.started)
            rig.bridge.sync(hint: Self.stopped)
            rig.bridge.sync(hint: Self.released)
            #expect(rig.told == before + [.outputStarted, .outputReleased])
        }
    }

    @Test func aShortSoundReleasedAfterAStopTheHostHeard() {
        let rig = Rig()
        rig.state = (Self.stopped, Self.sound)
        rig.bridge.sync(hint: Self.started)
        rig.state = (Self.released, Self.sound)
        rig.bridge.sync(hint: Self.started)
        #expect(rig.told == [.outputStarted, .outputStopped, .outputStarted, .outputReleased])
    }

    @Test func aStartHintOfASoundTheHostAlreadySeesAddsNothing() {
        let rig = Rig()
        // An edge's look told the start before its hint arrived.
        rig.state = (Self.started, Self.sound)
        rig.bridge.sync()
        rig.bridge.sync(hint: Self.started)
        #expect(rig.told == [.outputStarted])
        // The stream stopped again before a hint of an earlier start ran: the
        // stop is told, and no second sound.
        rig.state = (Self.stopped, Self.sound)
        rig.bridge.sync(hint: Self.started)
        #expect(rig.told == [.outputStarted, .outputStopped])
        // No other hint makes a sound of a state that did not change.
        for hint in [Self.stopped, Self.released, Self.silent, Self.sound] {
            rig.bridge.sync(hint: hint)
        }
        #expect(rig.told == [.outputStarted, .outputStopped])
        // The same for a release of a stream the host saw run.
        rig.state = (Self.started, Self.sound)
        rig.bridge.sync()
        rig.state = (Self.released, Self.sound)
        rig.bridge.sync(hint: Self.started)
        #expect(rig.told == [.outputStarted, .outputStopped, .outputStarted, .outputReleased])
    }

    @Test func aSoundReadWhenTheHandlerIsSetDoesNotHideTheNext() {
        // The first sound's start hint predates the handler and never comes.
        let rig = Rig()
        rig.state = (Self.stopped, Self.sound)
        rig.bridge.sync()
        rig.state = (Self.released, Self.sound)
        rig.bridge.sync(hint: Self.released)
        expectAWholeSoundToBeHeard(rig)
    }

    @Test func aStartHintWhoseReadFailsDoesNotHideTheNextSound() {
        // A look told the sound before the failed read of its start's hint.
        let rig = Rig()
        rig.state = (Self.stopped, Self.sound)
        rig.bridge.sync(hint: Self.released)
        rig.state = nil
        rig.bridge.sync(hint: Self.started)
        rig.state = (Self.released, Self.sound)
        rig.bridge.sync(hint: Self.released)
        expectAWholeSoundToBeHeard(rig)
    }

    @Test func aSoundToldAfterItsStartHintsReadFailedDoesNotHideTheNext() {
        // The read of the start's hint fails, and the stop's hint tells it.
        let rig = Rig()
        rig.state = nil
        rig.bridge.sync(hint: Self.started)
        rig.state = (Self.stopped, Self.sound)
        rig.bridge.sync(hint: Self.stopped)
        rig.state = (Self.released, Self.sound)
        rig.bridge.sync(hint: Self.released)
        expectAWholeSoundToBeHeard(rig)
    }

    /// A sound that started, stopped and was released before its hints ran:
    /// the state is the same as before it, and only its start's hint says that
    /// there was one.
    private func expectAWholeSoundToBeHeard(_ rig: Rig) {
        let before = rig.told
        rig.bridge.sync(hint: Self.started)
        rig.bridge.sync(hint: Self.stopped)
        rig.bridge.sync(hint: Self.released)
        #expect(rig.told == before + [.outputStarted, .outputReleased])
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
