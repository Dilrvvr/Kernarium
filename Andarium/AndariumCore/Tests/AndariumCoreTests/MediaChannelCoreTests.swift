// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// A shell that answers each command with a fixed text and exit code.
private final class ScriptedShell: GuestShell, @unchecked Sendable {
    private let lock = NSLock()
    private var answers: [String: GuestShellOutput]
    private(set) var commands: [String] = []

    init(_ answers: [String: GuestShellOutput]) { self.answers = answers }

    func set(_ command: String, _ output: GuestShellOutput) { lock.withLock { answers[command] = output } }

    func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
        lock.withLock {
            commands.append(command)
            return answers[command] ?? GuestShellOutput(text: "", exitCode: 127)
        }
    }
}

private func fixture(_ name: String) throws -> String {
    var url = URL(fileURLWithPath: #filePath)
    for _ in 0..<5 { url.deleteLastPathComponent() }
    return try String(contentsOf: url.appendingPathComponent("tests/unit/andarium/fixtures/\(name)"), encoding: .utf8)
}

struct MediaChannelCoreTests {
    // MARK: The dump reader

    @Test func theReadCommandPutsAndroidsClockFirst() {
        #expect(DumpMediaSource.readCommand.hasPrefix("dumpsys alarm | grep -m1 -o 'nowELAPSED=[0-9]*';"))
        #expect(DumpMediaSource.readCommand.hasSuffix("dumpsys media_session"))
    }

    @Test func theDispatchCommandIsAFixedKeyword() {
        #expect(DumpMediaSource.dispatchCommand(for: .play) == "cmd media_session dispatch play")
        #expect(DumpMediaSource.dispatchCommand(for: .fastForward) == "cmd media_session dispatch fast-forward")
        // A seek needs the media bridge.
        #expect(DumpMediaSource.dispatchCommand(for: .seek(positionMs: 5)) == nil)
    }

    @Test func aCompleteDumpGivesTheChosenSession() async throws {
        let text = try fixture("media-session-dump-r29.txt")
        let source = DumpMediaSource(shell: ScriptedShell([DumpMediaSource.readCommand: .init(text: text, exitCode: 0)]))
        let reading = try await source.read()
        guard case .session(let session?) = reading.outcome else {
            Issue.record("no session: \(reading)")
            return
        }
        #expect(session.package == "org.lineageos.twelve")
        #expect(session.isPlaying)
        #expect(session.source == .dump)
        #expect(reading.uptimeMs != nil)
    }

    @Test func aCompleteDumpWithNoSessionSaysSo() async throws {
        let text = try fixture("media-session-dump-r29-no-session.txt")
        let source = DumpMediaSource(shell: ScriptedShell([DumpMediaSource.readCommand: .init(text: text, exitCode: 0)]))
        #expect(try await source.read().outcome == .session(nil))
    }

    @Test func anIncompleteOrEmptyAnswerSaysNothingSoWhatIsKnownStays() async throws {
        let text = try fixture("media-session-dump-r29.txt")
        // Cut in the middle of the first session.
        let cut = String(text.prefix(text.count / 2))
        for answer in [cut, "", "dumpsys: not found\n"] {
            let source = DumpMediaSource(shell: ScriptedShell([DumpMediaSource.readCommand: .init(text: answer, exitCode: 0)]))
            #expect(try await source.read().outcome == .unreadable, "\(answer.prefix(20))")
        }
    }

    @Test func aCommandReachesOnlyTheMediaButtonSessionTheLastReadingNamed() async throws {
        let text = try fixture("media-session-dump-r29.txt")
        let shell = ScriptedShell([
            DumpMediaSource.readCommand: .init(text: text, exitCode: 0),
            "cmd media_session dispatch pause": .init(text: "", exitCode: 0),
            "cmd media_session dispatch next": .init(text: "", exitCode: 1),
        ])
        let source = DumpMediaSource(shell: shell)
        // Nothing has been read: nothing is reachable.
        #expect(try await source.send(.pause, to: "org.lineageos.twelve") == .noSuchSession)
        _ = try await source.read()
        #expect(try await source.send(.pause, to: "org.lineageos.twelve") == .sent)
        #expect(try await source.send(.next, to: "org.lineageos.twelve") == .failed)
        // Another package is not the one the key would reach.
        #expect(try await source.send(.pause, to: "com.example.other") == .noSuchSession)
        #expect(try await source.send(.seek(positionMs: 1), to: "org.lineageos.twelve") == .notSupported)
        #expect(shell.commands.filter { $0.hasPrefix("cmd ") } == [
            "cmd media_session dispatch pause", "cmd media_session dispatch next",
        ])
    }

    // MARK: The schedule

    @Test func aStreamsStartReadsAndThenReadsEveryTenSecondsWhileItRuns() {
        var schedule = MediaReadScheduler()
        #expect(schedule.audio(.outputStarted, now: 100) == .read)
        #expect(schedule.readFinished(now: 100.2) == .arm(after: 10))
        #expect(schedule.timerFired(now: 110.2) == .read)
        #expect(schedule.readFinished(now: 110.4) == .arm(after: 10))
    }

    @Test func aStreamsStopReadsOnceMoreAndThenStops() {
        var schedule = MediaReadScheduler()
        _ = schedule.audio(.outputStarted, now: 100)
        _ = schedule.readFinished(now: 100.2)
        #expect(schedule.audio(.outputStopped, now: 105) == .read)
        #expect(schedule.readFinished(now: 105.2) == .none)
        // A release after the stop says nothing new.
        #expect(schedule.audio(.outputReleased, now: 106) == .none)
    }

    @Test func aSilentGuestIsNeverRead() {
        var schedule = MediaReadScheduler()
        for event in [AudioEvent.silence, .sound, .interruptionBegan, .interruptionEnded(shouldResume: true), .routeLost] {
            #expect(schedule.audio(event, now: 100) == .none)
        }
        #expect(schedule.audio(.outputStopped, now: 100) == .none)
        #expect(schedule.audio(.outputReleased, now: 100) == .none)
        #expect(!schedule.streamRunning && !schedule.reading)
    }

    @Test func atMostOneReadIsInFlightAndATriggerMeanwhileReadsOnceMore() {
        var schedule = MediaReadScheduler()
        #expect(schedule.audio(.outputStarted, now: 100) == .read)
        #expect(schedule.audio(.outputStopped, now: 100.1) == .none)
        #expect(schedule.audio(.outputStarted, now: 100.2) == .none)
        #expect(schedule.timerFired(now: 100.3) == .none)
        // One more read for all that arrived, once the gap has passed, then
        // the interval.
        #expect(schedule.readFinished(now: 101.5) == .read)
        #expect(schedule.readFinished(now: 101.7) == .arm(after: 10))
    }

    @Test func aCommandReadsAfterTheSessionSettles() {
        var schedule = MediaReadScheduler()
        #expect(schedule.commandSent() == .arm(after: 1))
        #expect(schedule.timerFired(now: 101) == .read)
        #expect(schedule.readFinished(now: 101.2) == .none)
    }

    @Test func aSourceThatSaysItChangedIsReadWhetherOrNotSoundPlaysOneReadAtATime() {
        var schedule = MediaReadScheduler()
        #expect(schedule.sourceChanged(now: 100) == .read)
        // One more for what arrived meanwhile, the moment the read returns, and
        // no interval timer: no stream plays.
        #expect(schedule.sourceChanged(now: 100.1) == .none)
        #expect(schedule.readFinished(now: 100.25) == .read)
        #expect(schedule.readFinished(now: 100.3) == .none)
        // A change is read at once, whatever the gap since the last read.
        #expect(schedule.sourceChanged(now: 100.4) == .read)
    }

    @Test func aChangeTheSourcePushesIsNotHeldForTheGapOfTheReadsThatAreAsked() {
        // The recording: the stream starts, the read returns, and the guest's
        // Pause arrives as a frame 0.1 s later. It used to wait 0.9 s.
        var schedule = MediaReadScheduler()
        #expect(schedule.audio(.outputStarted, now: 10) == .read)
        #expect(schedule.readFinished(now: 10.01) == .arm(after: 10))
        #expect(schedule.sourceChanged(now: 10.1) == .read)
        #expect(schedule.readFinished(now: 10.11) == .arm(after: 10))
        // A change that waits behind an asked read is read when it returns.
        #expect(schedule.timerFired(now: 20.11) == .read)
        #expect(schedule.sourceChanged(now: 20.2) == .none)
        #expect(schedule.readFinished(now: 20.3) == .read)
        // It takes the place of the read that waited for the gap.
        var waiting = MediaReadScheduler()
        _ = waiting.audio(.outputStarted, now: 30)
        _ = waiting.readFinished(now: 30.01)
        #expect(wait(waiting.audio(.outputStopped, now: 30.2)) != nil)
        #expect(waiting.sourceChanged(now: 30.3) == .read)
        #expect(waiting.readFinished(now: 30.31) == .none)
    }

    @Test func aNewRunForgetsEverything() {
        var schedule = MediaReadScheduler()
        _ = schedule.audio(.outputStarted, now: 100)
        #expect(schedule.reset() == .cancelTimer)
        #expect(schedule == MediaReadScheduler())
    }

    // MARK: The least gap between reads

    /// The wait of an `arm`, or nil for any other action.
    private func wait(_ action: MediaReadScheduler.Action) -> Double? {
        if case .arm(let seconds) = action { return seconds }
        return nil
    }

    @Test func aTriggerWithinTheGapWaitsForItAndReadsTheStateOfThatMoment() {
        var schedule = MediaReadScheduler()
        #expect(schedule.audio(.outputStarted, now: 100) == .read)
        #expect(schedule.readFinished(now: 100.1) == .arm(after: 10))
        // The stream stops 0.3 s after the read began: the read waits.
        let wait = wait(schedule.audio(.outputStopped, now: 100.3))
        #expect(abs((wait ?? -1) - 0.7) < 1e-9)
        #expect(schedule.timerFired(now: 101) == .read)
        #expect(schedule.readFinished(now: 101.1) == .none)
    }

    @Test func aStreamThatFlapsEveryFiftyMillisecondsIsReadOncePerSecond() {
        var schedule = MediaReadScheduler()
        var reads = 0
        var timerDue: Double?
        var now = 100.0
        func apply(_ action: MediaReadScheduler.Action) {
            switch action {
            case .read:
                reads += 1
                timerDue = nil
                // The read returns at once.
                apply(schedule.readFinished(now: now))
            case .arm(let seconds): timerDue = now + seconds
            case .cancelTimer: timerDue = nil
            case .none: break
            }
        }
        for step in 0..<200 {
            now = 100 + Double(step) * 0.05
            if let due = timerDue, due <= now {
                timerDue = nil
                apply(schedule.timerFired(now: now))
            }
            apply(schedule.audio(step.isMultiple(of: 2) ? .outputStarted : .outputStopped, now: now))
        }
        // Ten seconds of flapping: one read for each second at most (and the
        // periodic one while the stream runs adds none inside the gap).
        #expect(reads <= 11)
        #expect(reads >= 9)
    }

    @Test func theGapStillHoldsTheReadsThatAreAskedAfterAPushedOne() {
        var schedule = MediaReadScheduler()
        _ = schedule.audio(.outputStarted, now: 100)
        _ = schedule.readFinished(now: 100.1)
        #expect(schedule.sourceChanged(now: 100.2) == .read)
        _ = schedule.readFinished(now: 100.21)
        // The pushed read did not start a gap of its own: the asked read waits
        // for the gap of the asked one before it.
        #expect(abs((wait(schedule.audio(.outputStopped, now: 100.5)) ?? -1) - 0.5) < 1e-9)
    }

    @Test func aSourceThatPushesAtTheModelsRateIsReadOncePerFrameAndNeverTwiceAtOnce() {
        // The model applies four frames a second, and a read is in flight at
        // most once: the reads are the frames and the one that waited.
        var schedule = MediaReadScheduler()
        var reads = 0
        var open = 0
        var maxOpen = 0
        for step in 0..<40 {
            let now = 100 + Double(step) * 0.25
            if schedule.sourceChanged(now: now) == .read { reads += 1; open += 1; maxOpen = max(maxOpen, open) }
            // Every other read returns after the next frame.
            if step.isMultiple(of: 2), open > 0 {
                open -= 1
                if schedule.readFinished(now: now + 0.1) == .read { reads += 1; open += 1; maxOpen = max(maxOpen, open) }
            }
        }
        #expect(maxOpen == 1 && reads <= 41)
    }

    @Test func theTriggerThatArrivedInsideTheGapIsNotLostWhenTheTimerReplacesIt() {
        var schedule = MediaReadScheduler()
        _ = schedule.audio(.outputStarted, now: 100)
        _ = schedule.readFinished(now: 100.1)
        #expect(abs((wait(schedule.audio(.outputStopped, now: 100.2)) ?? -1) - 0.8) < 1e-9)
        // A second trigger in the gap re-arms to the same moment.
        #expect(abs((wait(schedule.audio(.outputStarted, now: 100.5)) ?? -1) - 0.5) < 1e-9)
        #expect(schedule.timerFired(now: 101) == .read)
    }
}

/// A source that is entered after its run ended touches no guest.
struct DumpMediaSourceCancellationTests {
    @Test func aCancelledReadOrSendReachesNoShell() async throws {
        let shell = ScriptedShell([:])
        let source = DumpMediaSource(shell: shell)
        let gate = AsyncGate()
        let task = Task {
            await gate.wait()
            var thrown = 0
            do { _ = try await source.read() } catch is CancellationError { thrown += 1 } catch {}
            do { _ = try await source.send(.pause, to: "com.example.music") } catch is CancellationError { thrown += 1 } catch {}
            return thrown
        }
        task.cancel()
        await gate.open()
        #expect(await task.value == 2)
        #expect(shell.commands.isEmpty)
    }

    /// Opens once, for any number of waiters.
    private actor AsyncGate {
        private var isOpen = false
        private var waiters: [CheckedContinuation<Void, Never>] = []
        func wait() async {
            if isOpen { return }
            await withCheckedContinuation { waiters.append($0) }
        }
        func open() {
            isOpen = true
            for waiter in waiters { waiter.resume() }
            waiters = []
        }
    }
}
