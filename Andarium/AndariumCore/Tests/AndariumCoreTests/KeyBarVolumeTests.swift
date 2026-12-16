// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// The key bar's Volume key (`KeyBarVolume.swift`): what Android's shell says, how a quick run of swipes
// is carried out in order with no step lost and no read between a step and its read-back, and what
// the key does when the guest does not answer. The guest is a stand-in that runs the commands as the
// device's shell does and notes how many ran at once.

private struct Unreachable: Error {}

private actor FakeAndroid {
    var level: Int
    let maximum: Int
    private(set) var commands: [String] = []
    private(set) var running = 0
    private(set) var mostRunningAtOnce = 0
    var delay = Duration.zero
    var fails = false
    var answersGarbage = false
    var answersNothing = false
    var hangs = false
    /// A command that waits here does not return, whatever cancels it, as a connection that waits on an
    /// attempt to connect does not (`AdbSession`); once the gate opens it carries on as the shell would.
    var gate: Gate?

    init(level: Int = 9, maximum: Int = 15) {
        self.level = level
        self.maximum = maximum
    }

    func set(
        delay: Duration = .zero, fails: Bool = false, garbage: Bool = false, empty: Bool = false, hangs: Bool = false
    ) {
        self.delay = delay
        self.fails = fails
        answersGarbage = garbage
        answersNothing = empty
        self.hangs = hangs
    }

    func set(level: Int) { self.level = level }

    /// How many volume steps the commands that came in carry, and whether none is out now: a level
    /// reached on the way is not the level at the end.
    func stepsSent() -> Int { commands.reduce(0) { $0 + $1.components(separatedBy: "adj-volume").count - 1 } }
    var isIdle: Bool { running == 0 }

    func set(gate: Gate?) { self.gate = gate }

    func run(_ command: String) async throws -> String {
        running += 1
        mostRunningAtOnce = max(mostRunningAtOnce, running)
        defer { running -= 1 }
        commands.append(command)
        if let gate { await gate.wait() }
        if hangs { try await Task.sleep(for: .seconds(60)) }
        if delay > .zero { try await Task.sleep(for: delay) }
        if fails { throw Unreachable() }
        var output = ""
        for part in command.split(separator: ";").map({ $0.trimmingCharacters(in: .whitespaces) }) {
            if part.hasSuffix("RAISE") { level = min(maximum, level + 1) }
            if part.hasSuffix("LOWER") { level = max(0, level - 1) }
            if part == VolumeLevel.readCommand {
                output =
                    answersNothing ? "" : answersGarbage ? "Error" : "volume is \(level) in range [0..\(maximum)]\n"
            }
        }
        return output
    }
}

/// A gate that a test opens, which stays open. Waiting at it cannot be cancelled.
private final class Gate: @unchecked Sendable {
    private let lock = NSLock()
    private var isOpen = false
    private var waiters: [CheckedContinuation<Void, Never>] = []

    func wait() async {
        await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
            lock.lock()
            if isOpen {
                lock.unlock()
                continuation.resume()
            } else {
                waiters.append(continuation)
                lock.unlock()
            }
        }
    }

    func open() {
        lock.lock()
        isOpen = true
        let resumed = waiters
        waiters = []
        lock.unlock()
        for waiter in resumed { waiter.resume() }
    }
}

/// A channel for the tests. Its deadline is far past anything a test waits for, except in the tests that are
/// about the deadline, which give their own: a test of something else must not depend on the clock, which a
/// process that is starved can run past.
@MainActor
private func channel(_ android: FakeAndroid, events: Events? = nil, deadline: Duration = .seconds(120))
    -> KeyBarVolume
{
    let volume = KeyBarVolume(deadline: deadline) { command, _ in try await android.run(command) }
    if let events { volume.report = { events.list.append($0) } }
    return volume
}

@MainActor
private final class Events {
    var list: [KeyBarVolume.Event] = []
}

/// Polls from outside the main actor, so that the channel's own tasks (which run on it) get their turns
/// while the test waits. (Not named `eventually`: the module's blocking helper of that name would be picked
/// for a closure that has no `await`, and would hold the main actor.)
private func volumeSettles(
    polls: Int = 2000, _ condition: @escaping @MainActor @Sendable () async -> Bool
) async -> Bool {
    // The wait is a count of polls, about ten seconds of them, and not a time: in the whole run of the
    // module's tests the process can be starved for longer than that, and a wait that counts the clock
    // would give up on a channel that has not been given a turn.
    for _ in 0..<polls {
        if await condition() { return true }
        try? await Task.sleep(for: .milliseconds(5))
    }
    return await condition()
}

/// Reads Android's level on a channel with a short deadline, and asks again if the read ran out of it: the
/// whole run of the module's tests can starve the process for longer than the deadline, and the tests of the
/// deadline need a level confirmed before they begin, not a read that was given its turn in time.
@MainActor
private func volumeRead(_ volume: KeyBarVolume, level: Int) async -> Bool {
    for _ in 0..<100 {
        volume.refresh()
        if await volumeSettles(polls: 100, { volume.shown?.level == level }) { return true }
    }
    return false
}

struct VolumeLevelTests {
    @Test func parsesWhatTheShellSays() {
        #expect(VolumeLevel.parse("volume is 7 in range [0..15]") == VolumeLevel(level: 7, maximum: 15))
        #expect(VolumeLevel.parse("\nvolume is 0 in range [0..25]\n") == VolumeLevel(level: 0, maximum: 25))
        #expect(VolumeLevel.parse("") == nil)
        #expect(VolumeLevel.parse("Error: a package check failed") == nil)
        #expect(VolumeLevel.parse("volume is x in range [0..15]") == nil)
    }

    @Test func saysItsLevelAsAShareOfTheMaximum() {
        #expect(VolumeLevel(level: 14, maximum: 15).percent == 93)
        #expect(VolumeLevel(level: 13, maximum: 15).percent == 87)
        #expect(VolumeLevel(level: 0, maximum: 15).percent == 0)
        #expect(VolumeLevel(level: 15, maximum: 15).percent == 100)
        #expect(VolumeLevel(level: 3, maximum: 0).percent == nil)
    }

    @Test func aStepStopsAtTheEnds() {
        #expect(VolumeLevel(level: 15, maximum: 15).stepped(up: true).level == 15)
        #expect(VolumeLevel(level: 0, maximum: 15).stepped(up: false).level == 0)
        #expect(VolumeLevel(level: 7, maximum: 15).stepped(up: true).level == 8)
        #expect(VolumeLevel(level: 7, maximum: 15).stepped(up: false).level == 6)
    }

    @Test func theCommandsAreTheOnesTheAudioServiceTakes() {
        #expect(VolumeLevel.stepCommand(up: true) == "cmd audio adj-volume 3 RAISE")
        #expect(VolumeLevel.stepCommand(up: false) == "cmd audio adj-volume 3 LOWER")
        #expect(VolumeLevel.readCommand == "cmd media_session volume --stream 3 --get")
    }
}

@MainActor
struct KeyBarVolumeTests {
    @Test func aReadShowsAndroidsLevel() async {
        let android = FakeAndroid(level: 9)
        let volume = channel(android)
        #expect(volume.shown == nil)
        volume.refresh()
        #expect(await volumeSettles { volume.shown == VolumeLevel(level: 9, maximum: 15) })
        #expect(await android.commands == [VolumeLevel.readCommand])
    }

    @Test func aSwipeShowsItsStepAtOnceAndTheReadSettlesIt() async {
        let android = FakeAndroid(level: 15)
        await android.set(delay: .milliseconds(100))
        let volume = channel(android)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 15 })
        volume.step(up: false)
        // Before Android has answered, the key already says the step.
        #expect(volume.shown?.level == 14)
        #expect(await volumeSettles { await android.level == 14 && volume.shown?.level == 14 })
    }

    @Test func quickSwipesLoseNoStep() async {
        let android = FakeAndroid(level: 3)
        await android.set(delay: .milliseconds(60))
        let volume = channel(android)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 3 })
        // Ten swipes up, four down, one up, while the commands take their time.
        let swipes = Array(repeating: true, count: 10) + Array(repeating: false, count: 4) + [true]
        for up in swipes {
            volume.step(up: up)
            try? await Task.sleep(for: .milliseconds(7))
        }
        #expect(
            await volumeSettles {
                let sent = await android.stepsSent()
                let idle = await android.isIdle
                let level = await android.level
                return sent == swipes.count && idle && level == 3 + 10 - 4 + 1 && volume.shown?.level == 10
            })
        let commands = await android.commands
        let steps = commands.flatMap { $0.split(separator: ";") }.map { $0.trimmingCharacters(in: .whitespaces) }
            .filter { $0.contains("adj-volume") }
        // Each swipe is one `adj-volume`, in the order of the swipes.
        #expect(steps == swipes.map { VolumeLevel.stepCommand(up: $0) })
    }

    @Test func swipesAtTheEndAreStillSentInOrder() async {
        // Up past the maximum then down: Android clamps each in turn, so the order matters.
        let android = FakeAndroid(level: 14)
        await android.set(delay: .milliseconds(40))
        let volume = channel(android)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 14 })
        for up in [true, true, true, false] { volume.step(up: up) }
        #expect(volume.shown?.level == 14)
        // Up, up, up, down from 14: Android clamps at 15 and ends at 14 only if the order is kept.
        #expect(
            await volumeSettles {
                let sent = await android.stepsSent()
                let idle = await android.isIdle
                return sent == 4 && idle
            })
        #expect(await android.level == 14)
        #expect(await volumeSettles { volume.shown?.level == 14 })
    }

    @Test func aReadNeverRunsBetweenAStepAndItsReadBack() async {
        let android = FakeAndroid(level: 5)
        await android.set(delay: .milliseconds(50))
        let volume = channel(android)
        // A read, a swipe and a read, asked for while the first runs.
        volume.refresh()
        volume.step(up: true)
        volume.refresh()
        volume.step(up: true)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 7 })
        #expect(await android.mostRunningAtOnce == 1)
        // Each command that steps reads back in the same command, so a step is never without its read.
        for command in await android.commands where command.contains("adj-volume") {
            #expect(command.hasSuffix(VolumeLevel.readCommand), "\(command)")
        }
    }

    @Test func aReadThatFindsAnotherLevelIsShownAndReported() async {
        let android = FakeAndroid(level: 8)
        let events = Events()
        let volume = channel(android, events: events)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 8 })
        // Android's own volume changed meanwhile.
        await android.set(level: 12)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 12 })
        #expect(events.list == [.changed(VolumeLevel(level: 12, maximum: 15))])
    }

    @Test func aReadThatAgreesIsNotReported() async {
        let android = FakeAndroid(level: 8)
        let events = Events()
        let volume = channel(android, events: events)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 8 })
        volume.step(up: true)
        #expect(await volumeSettles { await android.level == 9 && volume.shown?.level == 9 })
        // The first read has nothing before it to differ from, and the step's answer is what was shown.
        #expect(events.list.isEmpty)
    }

    @Test func aSwipeBeforeAnyReadShowsNothingUntilAndroidAnswers() async {
        let android = FakeAndroid(level: 6)
        await android.set(delay: .milliseconds(80))
        let volume = channel(android)
        volume.step(up: true)
        #expect(volume.shown == nil)
        #expect(await volumeSettles { volume.shown?.level == 7 })
    }

    @Test func aSwipeBeforeAnyReadIsSaidWhenItsLevelIsConfirmed() async {
        let android = FakeAndroid(level: 6)
        await android.set(delay: .milliseconds(40))
        let events = Events()
        let volume = channel(android, events: events)
        volume.step(up: true)
        #expect(await volumeSettles { volume.shown?.level == 7 })
        #expect(events.list == [.changed(VolumeLevel(level: 7, maximum: 15))])
        // The swipes that come after it, with a level shown, are not said twice.
        volume.step(up: true)
        #expect(await volumeSettles { volume.shown?.level == 8 && !volume.isUnanswered })
        try? await Task.sleep(for: .milliseconds(100))
        #expect(events.list == [.changed(VolumeLevel(level: 7, maximum: 15))])
    }

    @Test func theFirstReadAloneIsNotSaid() async {
        let android = FakeAndroid(level: 6)
        let events = Events()
        let volume = channel(android, events: events)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 6 })
        try? await Task.sleep(for: .milliseconds(50))
        #expect(events.list.isEmpty)
    }

    // MARK: A swipe made while a read is out

    @Test func aSwipeBehindAReadThatFailsIsReportedOnceAndNeverSent() async {
        let android = FakeAndroid(level: 9)
        let events = Events()
        let volume = channel(android, events: events)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 9 })
        // Landing on the key reads again; Android is slow and the read fails; a swipe comes meanwhile.
        await android.set(delay: .milliseconds(150), fails: true)
        volume.refresh()
        #expect(await volumeSettles { await android.commands.count == 2 })
        volume.step(up: true)
        #expect(await volumeSettles { volume.isUnanswered })
        try? await Task.sleep(for: .milliseconds(100))
        #expect(events.list == [.unanswered])
        #expect(await android.stepsSent() == 0)
        #expect(volume.shown?.level == 9)
    }

    @Test func aSwipeBehindTheFirstReadThatFailsOrIsNotUnderstoodIsReportedOnce() async {
        for (fails, garbage, empty) in [(true, false, false), (false, true, false), (false, false, true)] {
            let android = FakeAndroid(level: 9)
            await android.set(delay: .milliseconds(100), fails: fails, garbage: garbage, empty: empty)
            let events = Events()
            let volume = channel(android, events: events)
            volume.refresh()
            #expect(await volumeSettles { await android.commands.count == 1 })
            volume.step(up: true)
            #expect(await volumeSettles { volume.isUnanswered })
            try? await Task.sleep(for: .milliseconds(100))
            #expect(events.list == [.unanswered], "fails \(fails), garbage \(garbage), empty \(empty)")
            #expect(await android.stepsSent() == 0)
            #expect(volume.shown == nil)
            // The swipe is not carried over: the next read confirms a level and says nothing of it.
            await android.set()
            volume.refresh()
            #expect(await volumeSettles { volume.shown?.level == 9 && !volume.isUnanswered })
            try? await Task.sleep(for: .milliseconds(100))
            #expect(events.list == [.unanswered], "fails \(fails), garbage \(garbage), empty \(empty)")
        }
    }

    @Test func aSwipeBehindAReadThatNeverReturnsIsReportedOnceAtTheDeadline() async {
        let android = FakeAndroid(level: 9)
        await android.set(hangs: true)
        let events = Events()
        let volume = channel(android, events: events, deadline: .milliseconds(150))
        volume.refresh()
        #expect(await volumeSettles { await android.commands.count == 1 })
        volume.step(up: false)
        #expect(await volumeSettles { volume.isUnanswered })
        try? await Task.sleep(for: .milliseconds(100))
        #expect(events.list == [.unanswered])
        #expect(await android.stepsSent() == 0)
    }

    @Test func swipesBehindTheFirstReadAreConfirmedOnceWhenTheirLevelIsKnown() async {
        let android = FakeAndroid(level: 9)
        await android.set(delay: .milliseconds(100))
        let events = Events()
        let volume = channel(android, events: events)
        volume.refresh()
        #expect(await volumeSettles { await android.commands.count == 1 })
        volume.step(up: true)
        volume.step(up: true)
        #expect(volume.shown == nil)
        #expect(await volumeSettles { await android.level == 11 && !events.list.isEmpty })
        try? await Task.sleep(for: .milliseconds(150))
        // The read that came first said 9, and the swipes that waited came to 11: that is said, once.
        #expect(events.list == [.changed(VolumeLevel(level: 11, maximum: 15))])
        #expect(volume.shown?.level == 11)
    }

    @Test func aFailedReadWithNoSwipeIsStillSilentAfterAConfirmedLevel() async {
        let android = FakeAndroid(level: 9)
        let events = Events()
        let volume = channel(android, events: events)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 9 })
        await android.set(delay: .milliseconds(100), fails: true)
        volume.refresh()
        volume.refresh()
        #expect(await volumeSettles { volume.isUnanswered })
        try? await Task.sleep(for: .milliseconds(100))
        #expect(events.list.isEmpty)
    }

    // MARK: The guest does not answer

    @Test func aGuestThatThrowsLeavesTheLastConfirmedLevelAndSaysSoOnce() async {
        let android = FakeAndroid(level: 9)
        let events = Events()
        let volume = channel(android, events: events)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 9 })
        await android.set(fails: true)
        for _ in 0..<3 { volume.step(up: true) }
        #expect(await volumeSettles { volume.isUnanswered })
        #expect(volume.shown?.level == 9, "the key shows a level Android never confirmed")
        // The steps behind the failed one were dropped, not sent late: one failure, one report.
        try? await Task.sleep(for: .milliseconds(100))
        #expect(events.list == [.unanswered])
        #expect(await android.level == 9)
    }

    @Test func theSwipesBehindAFailedCommandAreDroppedNotSentLate() async {
        let android = FakeAndroid(level: 9)
        let events = Events()
        let volume = channel(android, events: events)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 9 })
        // The first swipe's command is out and slow, and fails; two more swipes arrive meanwhile.
        await android.set(delay: .milliseconds(150), fails: true)
        volume.step(up: true)
        #expect(await volumeSettles { await android.commands.count == 2 })
        volume.step(up: true)
        volume.step(up: true)
        #expect(await volumeSettles { volume.isUnanswered })
        try? await Task.sleep(for: .milliseconds(400))
        // Nothing was sent after the failure, and it was said once.
        #expect(await android.commands.count == 2)
        #expect(events.list == [.unanswered])
        #expect(volume.shown?.level == 9)
        #expect(await android.level == 9)
    }

    @Test func aReadThatFailsIsSilentAndKeepsTheLastLevel() async {
        let android = FakeAndroid(level: 9)
        let events = Events()
        let volume = channel(android, events: events)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 9 })
        // The key appears again, or VoiceOver comes to it, while Android is slow: nobody asked for a change.
        await android.set(fails: true)
        volume.refresh()
        #expect(await volumeSettles { volume.isUnanswered })
        try? await Task.sleep(for: .milliseconds(50))
        #expect(events.list.isEmpty)
        #expect(volume.shown?.level == 9)
        // The state is kept for the next read.
        await android.set(fails: false)
        volume.refresh()
        #expect(await volumeSettles { !volume.isUnanswered })
        #expect(events.list.isEmpty)
    }

    @Test func aReadThatIsNotUnderstoodBeforeAnySwipeIsSilentToo() async {
        let android = FakeAndroid(level: 9)
        await android.set(garbage: true)
        let events = Events()
        let volume = channel(android, events: events)
        volume.refresh()
        #expect(await volumeSettles { volume.isUnanswered })
        try? await Task.sleep(for: .milliseconds(50))
        #expect(events.list.isEmpty)
        #expect(volume.shown == nil)
    }

    @Test func aGuestThatAnswersWithNothingItUnderstandsIsNoAnswer() async {
        let android = FakeAndroid(level: 9)
        await android.set(garbage: true)
        let events = Events()
        let volume = channel(android, events: events)
        volume.step(up: true)
        #expect(await volumeSettles { volume.isUnanswered })
        #expect(volume.shown == nil)
        #expect(events.list == [.unanswered])
    }

    @Test func theNextSwipeTriesAgainAfterAFailure() async {
        let android = FakeAndroid(level: 9)
        let volume = channel(android)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 9 })
        await android.set(fails: true)
        volume.step(up: true)
        #expect(await volumeSettles { volume.isUnanswered })
        await android.set(fails: false)
        // The failed step never reached Android's audio service, so the next one is the first.
        volume.step(up: true)
        #expect(await volumeSettles { !volume.isUnanswered && volume.shown?.level == 10 })
        #expect(await android.level == 10)
    }

    @Test func aGuestThatNeverReturnsIsGivenUpOnAtTheDeadline() async {
        let android = FakeAndroid(level: 9)
        let volume = channel(android, deadline: .milliseconds(200))
        #expect(await volumeRead(volume, level: 9))
        await android.set(hangs: true)
        volume.step(up: true)
        #expect(await volumeSettles { volume.isUnanswered })
        #expect(volume.shown?.level == 9)
    }

    // MARK: A shell whose connection does not return

    @Test func aShellThatDoesNotReturnDoesNotHoldTheDeadline() async {
        let android = FakeAndroid(level: 9)
        let events = Events()
        let volume = channel(android, events: events, deadline: .milliseconds(150))
        #expect(await volumeRead(volume, level: 9))
        let gate = Gate()
        await android.set(gate: gate)
        defer { gate.open() }
        volume.step(up: true)
        // The command is stuck for good, and cancelling it does nothing: the deadline still says so.
        #expect(await volumeSettles { volume.isUnanswered })
        #expect(events.list == [.unanswered])
        #expect(volume.shown?.level == 9)
    }

    @Test func theSwipesAfterTheDeadlineAreKeptAndGoOutOnlyWhenTheExpiredCommandIsOver() async {
        let android = FakeAndroid(level: 9)
        let events = Events()
        let volume = channel(android, events: events, deadline: .milliseconds(150))
        #expect(await volumeRead(volume, level: 9))
        let gate = Gate()
        await android.set(gate: gate)
        volume.step(up: true)
        #expect(await volumeSettles { volume.isUnanswered })
        // Two swipes after the deadline: kept, shown at once, and not sent while the first is still out.
        await android.set(gate: nil)
        volume.step(up: true)
        volume.step(up: true)
        #expect(volume.shown?.level == 11)
        try? await Task.sleep(for: .milliseconds(200))
        #expect(await android.commands.count == 2)
        #expect(volume.shown?.level == 11)
        // The expired command returns, late, having done its step; then the kept swipes go out, in one command.
        gate.open()
        #expect(await volumeSettles { await android.commands.count == 3 })
        #expect(await volumeSettles { await android.level == 12 && volume.shown?.level == 12 && !volume.isUnanswered })
        #expect(await android.mostRunningAtOnce == 1)
        let last = await android.commands.last ?? ""
        #expect(last.components(separatedBy: "adj-volume").count - 1 == 2, "\(last)")
        // The expired command was reported once, as it expired; what the kept swipes found is said as the change it is.
        #expect(events.list == [.unanswered, .changed(VolumeLevel(level: 12, maximum: 15))])
    }

    @Test func whatAnExpiredCommandBringsIsIgnored() async {
        let android = FakeAndroid(level: 9)
        let events = Events()
        let volume = channel(android, events: events, deadline: .milliseconds(150))
        #expect(await volumeRead(volume, level: 9))
        let gate = Gate()
        await android.set(gate: gate)
        volume.step(up: true)
        #expect(await volumeSettles { volume.isUnanswered })
        gate.open()
        // It answers, late, with a level: the key and what was said do not change for it.
        try? await Task.sleep(for: .milliseconds(150))
        #expect(volume.shown?.level == 9)
        #expect(volume.isUnanswered)
        #expect(events.list == [.unanswered])
    }

    @Test func endingTheChannelWhileACommandIsOutLetsItGoAtOnce() async {
        let android = FakeAndroid(level: 9)
        let volume = channel(android, deadline: .seconds(30))
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 9 })
        let gate = Gate()
        await android.set(gate: gate)
        defer { gate.open() }
        volume.step(up: true)
        #expect(await volumeSettles { await android.commands.count == 2 })
        volume.end()
        volume.step(up: true)
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.commands.count == 2)
        #expect(volume.shown?.level == 10, "the swipe made before the end stays shown; none after it is taken")
    }

    @Test func aSwipeAfterTheRunIsOverChangesNothingTheKeyShows() async {
        let android = FakeAndroid(level: 9)
        let volume = channel(android)
        volume.refresh()
        #expect(await volumeSettles { volume.shown?.level == 9 })
        volume.end()
        volume.step(up: true)
        try? await Task.sleep(for: .milliseconds(100))
        #expect(volume.shown?.level == 9)
        #expect(await android.level == 9)
    }

    @Test func nothingIsSentOnceTheRunIsOver() async {
        let android = FakeAndroid(level: 9)
        let volume = channel(android)
        volume.end()
        volume.step(up: true)
        volume.refresh()
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.commands.isEmpty)
        #expect(volume.shown == nil)
    }
}

struct KeyBarSlideTests {
    private let here = CGPoint(x: 20, y: 30)
    private let there = CGPoint(x: 22, y: 31)

    @Test func aShortFlickIsOneStepAndATouchThatHasNotMovedIsNone() {
        var slide = KeyBarSlide()
        #expect(slide.steps(for: 0, from: here) == 0)
        #expect(slide.steps(for: 7, from: here) == 0)
        #expect(slide.steps(for: 8, from: here) == 1)
        #expect(slide.steps(for: 23, from: here) == 0)
        var down = KeyBarSlide()
        #expect(down.steps(for: -10, from: here) == -1)
    }

    @Test func eachFurtherStrideIsOneStepMore() {
        var slide = KeyBarSlide()
        var total = 0
        for travel in stride(from: CGFloat(0), through: 120, by: 4) { total += slide.steps(for: travel, from: here) }
        // 8 points for the first, 16 for each after it: 120 points come to 1 + 7.
        #expect(total == 1 + Int((120 - KeyBarSlide.first) / KeyBarSlide.stride))
        #expect(total == 8)
    }

    @Test func slidingBackTakesTheStepsBackAsASliderDoes() {
        var slide = KeyBarSlide()
        #expect(slide.steps(for: 40, from: here) == 3)
        #expect(slide.steps(for: 8, from: here) == -2)
        #expect(slide.steps(for: 0, from: here) == -1)
        // Past where it began, the other way.
        #expect(slide.steps(for: -9, from: here) == -1)
    }

    @Test func aNewTouchStartsFromNothing() {
        var slide = KeyBarSlide()
        _ = slide.steps(for: 50, from: here)
        slide = KeyBarSlide()
        #expect(slide.steps(for: 8, from: here) == 1)
    }

    @Test func aTouchThatWasCutOffIsNotCountedAgainstTheNextOne() {
        var slide = KeyBarSlide()
        #expect(slide.steps(for: 40, from: here) == 3)
        // The phone locked, or a call came in: the touch never ended. A short flick up that begins
        // elsewhere is one step louder, not two softer.
        #expect(slide.steps(for: 10, from: there) == 1)
        #expect(slide.steps(for: 10, from: there) == 0)
        #expect(slide.steps(for: 0, from: there) == -1)
        // The same for a cut-off slide down.
        var down = KeyBarSlide()
        #expect(down.steps(for: -40, from: here) == -3)
        #expect(down.steps(for: -10, from: there) == -1)
    }
}
