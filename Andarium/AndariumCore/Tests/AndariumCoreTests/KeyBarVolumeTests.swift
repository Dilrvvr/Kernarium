// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Observation
import Testing
@testable import AndariumCore

// The key bar's Volume key (`KeyBarVolume.swift`): what Android's shell says, how a quick run of swipes
// is carried out in order with no step lost and no read between a step and its read-back, and what
// the key does when the guest does not answer.
//
// No test here waits for time. The guest is a stand-in (`FakeAndroid`) whose commands wait until the test lets
// them go; the channel's deadline runs on a clock the test moves (`VirtualTime`); and a test waits for what the
// channel, the stand-in or the clock does (`Rig.until`), so how fast the Mac runs changes nothing it sees. What
// the channel does with an answer is looked at where the channel has nothing left to do but ask again
// (`Rig.atRest`): it never asks before it has dealt with what it was told.

private struct Unreachable: Error {}

/// Wakes a test that waits: the channel, the stand-in guest and the clock each ping it when they have done
/// something, and the test looks again. A test that is cancelled, as its time limit does, stops waiting.
private final class Beat: @unchecked Sendable {
    private let lock = NSLock()
    private var count = 0
    private var issued = 0
    private var waiters: [Int: CheckedContinuation<Void, Never>] = [:]

    var version: Int { lock.withLock { count } }

    func ping() {
        let woken = lock.withLock { () -> [CheckedContinuation<Void, Never>] in
            count += 1
            defer { waiters = [:] }
            return Array(waiters.values)
        }
        for waiter in woken { waiter.resume() }
    }

    /// Returns once there has been a ping since `seen`, or the waiting task has been cancelled.
    func wait(since seen: Int) async {
        let id = lock.withLock { () -> Int in
            issued += 1
            return issued
        }
        await withTaskCancellationHandler {
            await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
                lock.lock()
                if count != seen || Task.isCancelled {
                    lock.unlock()
                    continuation.resume()
                } else {
                    waiters[id] = continuation
                    lock.unlock()
                }
            }
        } onCancel: {
            let waiter = lock.withLock { waiters.removeValue(forKey: id) }
            waiter?.resume()
        }
    }
}

/// A clock that stands still until the test moves it. A wait on it ends when the clock has been moved its span on,
/// or when the wait is cancelled, as the system's ends.
private final class VirtualTime: @unchecked Sendable {
    private struct Sleeper {
        let id: Int
        let span: Duration
        let wake: Duration
        let continuation: CheckedContinuation<Void, Error>
    }

    private let lock = NSLock()
    private let beat: Beat
    private var now = Duration.zero
    private var issued = 0
    private var sleepers: [Sleeper] = []

    init(_ beat: Beat) { self.beat = beat }

    /// The spans being waited for now, in the order they were asked.
    var sleeping: [Duration] { lock.withLock { sleepers.map(\.span) } }

    func sleep(_ span: Duration) async throws {
        let id = lock.withLock { () -> Int in
            issued += 1
            return issued
        }
        try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
                lock.lock()
                if Task.isCancelled {
                    lock.unlock()
                    continuation.resume(throwing: CancellationError())
                    return
                }
                sleepers.append(Sleeper(id: id, span: span, wake: now + span, continuation: continuation))
                lock.unlock()
                beat.ping()
            }
        } onCancel: {
            let gone = lock.withLock { () -> Sleeper? in
                guard let at = sleepers.firstIndex(where: { $0.id == id }) else { return nil }
                return sleepers.remove(at: at)
            }
            gone?.continuation.resume(throwing: CancellationError())
            beat.ping()
        }
    }

    /// Moves the clock on and ends the waits that are due. Says how many.
    @discardableResult
    func advance(by span: Duration) -> Int {
        let due = lock.withLock { () -> [Sleeper] in
            now += span
            let due = sleepers.filter { $0.wake <= now }
            sleepers.removeAll { $0.wake <= now }
            return due
        }
        for sleeper in due { sleeper.continuation.resume() }
        beat.ping()
        return due.count
    }
}

/// A count that any thread may add to and read.
private final class Tally: @unchecked Sendable {
    private let lock = NSLock()
    private let beat: Beat
    private var count = 0

    init(_ beat: Beat) { self.beat = beat }

    var value: Int { lock.withLock { count } }

    func add() {
        lock.withLock { count += 1 }
        beat.ping()
    }
}

private actor FakeAndroid {
    var level: Int
    let maximum: Int
    private(set) var commands: [String] = []
    private(set) var running = 0
    private(set) var mostRunningAtOnce = 0
    /// How many held commands were cancelled, as the channel does when it gives up on one. Counted as the
    /// cancellation is made, not when the command notices.
    nonisolated let cancelled: Tally
    var fails = false
    private var failuresLeft = 0
    private var failuresApply = false
    var answersGarbage = false
    var answersNothing = false
    /// While set, a command waits after it arrives, as one does that Android is slow to answer, until the test lets
    /// it go. Cancelling it ends the wait, as it does a shell that can be cancelled.
    private var holding = false
    private var held: [Int: CheckedContinuation<Void, Error>] = [:]
    private var holdsIssued = 0
    /// A command that waits here does not return, whatever cancels it, as a connection that waits on an
    /// attempt to connect does not (`AdbSession`); once the gate opens it carries on as the shell would.
    var gate: Gate?
    private let beat: Beat

    init(level: Int = 9, maximum: Int = 15, beat: Beat) {
        self.level = level
        self.maximum = maximum
        self.beat = beat
        cancelled = Tally(beat)
    }

    func set(fails: Bool = false, garbage: Bool = false, empty: Bool = false) {
        self.fails = fails
        answersGarbage = garbage
        answersNothing = empty
    }

    func set(level: Int) { self.level = level }

    /// The next `count` commands fail, as one does that the shell gave up on. With `applying` the guest carries out
    /// their steps all the same, late, as Android does that was only slow.
    func failNext(_ count: Int, applying: Bool = false) {
        failuresLeft = count
        failuresApply = applying
    }

    func set(gate: Gate?) { self.gate = gate }

    /// From now on a command waits for `release` or `letGo`.
    func hold() { holding = true }

    /// Lets the commands that wait go. The ones that come after wait too.
    func release() {
        let all = held
        held = [:]
        for continuation in all.values { continuation.resume() }
        beat.ping()
    }

    /// Lets the commands that wait go, and stops holding.
    func letGo() {
        holding = false
        release()
    }

    /// How many volume steps the commands that came in carry, and whether none is out now: a level
    /// reached on the way is not the level at the end.
    func stepsSent() -> Int { commands.reduce(0) { $0 + $1.components(separatedBy: "adj-volume").count - 1 } }
    var isIdle: Bool { running == 0 }
    /// Whether the level is `level` and no command is out: what the last of a run of commands leaves.
    func isIdle(at level: Int) -> Bool { self.level == level && running == 0 }

    func run(_ command: String) async throws -> String {
        running += 1
        mostRunningAtOnce = max(mostRunningAtOnce, running)
        defer {
            running -= 1
            beat.ping()
        }
        commands.append(command)
        beat.ping()
        // Whether it waits for the test is settled as it arrives.
        let waits = holding
        if let gate { await gate.wait() }
        if waits { try await hold() }
        var failing = fails
        var carriesOut = !fails
        if failuresLeft > 0 {
            failuresLeft -= 1
            failing = true
            carriesOut = failuresApply
        }
        if failing && !carriesOut { throw Unreachable() }
        var output = ""
        for part in command.split(separator: ";").map({ $0.trimmingCharacters(in: .whitespaces) }) {
            if part.hasSuffix("RAISE") { level = min(maximum, level + 1) }
            if part.hasSuffix("LOWER") { level = max(0, level - 1) }
            if part == VolumeLevel.readCommand {
                output =
                    answersNothing ? "" : answersGarbage ? "Error" : "volume is \(level) in range [0..\(maximum)]\n"
            }
        }
        if failing { throw Unreachable() }
        return output
    }

    private func hold() async throws {
        holdsIssued += 1
        let id = holdsIssued
        try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
                if Task.isCancelled {
                    cancelled.add()
                    continuation.resume(throwing: CancellationError())
                } else {
                    held[id] = continuation
                }
            }
        } onCancel: {
            cancelled.add()
            Task { await self.cancelHeld(id) }
        }
    }

    private func cancelHeld(_ id: Int) {
        guard let continuation = held.removeValue(forKey: id) else { return }
        continuation.resume(throwing: CancellationError())
        beat.ping()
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

@MainActor
private final class Events {
    var list: [KeyBarVolume.Event] = []
}

/// A channel with a stand-in guest and a clock of its own, and what a test waits with.
@MainActor
private final class Rig {
    let beat: Beat
    let time: VirtualTime
    let android: FakeAndroid
    let events: Events
    let volume: KeyBarVolume

    init(level: Int = 9) {
        let beat = Beat()
        let time = VirtualTime(beat)
        let android = FakeAndroid(level: level, beat: beat)
        let events = Events()
        let volume = KeyBarVolume(sleep: { try await time.sleep($0) }) { command, _ in
            try await android.run(command)
        }
        volume.report = {
            events.list.append($0)
            beat.ping()
        }
        self.beat = beat
        self.time = time
        self.android = android
        self.events = events
        self.volume = volume
    }

    /// Waits until `condition` holds, looking again each time the channel, the guest or the clock has done
    /// something. It does not poll, and nothing in it is a time: a condition that never comes keeps the test
    /// waiting until its time limit cancels it. The wait gives up the main actor, so the channel's own turns
    /// run while the test waits.
    func until(_ condition: @MainActor () async -> Bool) async {
        while true {
            let seen = beat.version
            withObservationTracking {
                _ = volume.shown
                _ = volume.isUnanswered
            } onChange: { [beat] in
                beat.ping()
            }
            if await condition() { return }
            if Task.isCancelled {
                Issue.record("the test was cancelled while it waited for what the channel did not do")
                return
            }
            await beat.wait(since: seen)
        }
    }

    /// Waits until the guest has been sent `count` commands.
    func arrives(_ count: Int) async {
        await until { await android.commands.count >= count }
    }

    /// Reads Android's level and waits for the channel to show it. An answered command leaves no deadline running.
    func confirm(_ level: Int) async {
        volume.refresh()
        await until { volume.shown?.level == level }
        #expect(time.sleeping.isEmpty, "a command that was answered still has its deadline running")
    }

    /// Waits until the channel has done all it was to do with what it was told, and looks at it where it stands: the
    /// channel asks nothing before it has dealt with the answer to the question before, so a question that arrives
    /// as number `count` says the earlier answers are done with. The question is held, so that what it brings
    /// changes nothing the test is about to look at; `android.letGo()` lets it through.
    func atRest(commands count: Int) async {
        await android.hold()
        volume.refresh()
        await arrives(count)
    }

    /// Waits until the channel waits for its deadline, which is the one it has, and moves the clock to it.
    func runOutTheDeadline() async {
        await until { !time.sleeping.isEmpty }
        #expect(time.sleeping == [KeyBarVolume.deadline])
        time.advance(by: KeyBarVolume.deadline)
    }

    /// Nothing announces what a channel does not do. This gives its tasks a fixed number of turns, on the main
    /// actor and at the guest, before the test looks at what the guest was asked: a channel that did what it should
    /// not has done it by then, unless the Mac is so slow that it has not yet. (A right channel is never failed by
    /// it, whatever the Mac does.)
    func giveTurns() async {
        for _ in 0..<10 {
            await Task.yield()
            _ = await android.commands.count
        }
    }
}

/// A test waits for what the channel or the stand-in guest signals, never for time, so a channel that
/// stopped signalling would hold it for ever. The limit only ends such a hang, as a failure: a wait gives way
/// to the cancellation it brings. It is far past the longest a starved run has kept a test waiting, and no
/// passing test comes near it.
@MainActor
@Suite(.timeLimit(.minutes(5)))
struct KeyBarVolumeTests {
    @Test func aReadShowsAndroidsLevel() async {
        let rig = Rig(level: 9)
        #expect(rig.volume.shown == nil)
        rig.volume.refresh()
        await rig.until { rig.volume.shown == VolumeLevel(level: 9, maximum: 15) }
        #expect(await rig.android.commands == [VolumeLevel.readCommand])
    }

    @Test func aSwipeShowsItsStepAtOnceAndTheReadSettlesIt() async {
        let rig = Rig(level: 15)
        let (volume, android) = (rig.volume, rig.android)
        await rig.confirm(15)
        await android.hold()
        volume.step(up: false)
        await rig.arrives(2)
        // Android has not answered, and the key already says the step.
        #expect(volume.shown?.level == 14)
        #expect(await android.level == 15)
        await android.letGo()
        await rig.until { await android.level == 14 && volume.shown?.level == 14 }
    }

    @Test func quickSwipesLoseNoStep() async {
        let rig = Rig(level: 3)
        let (volume, android) = (rig.volume, rig.android)
        await rig.confirm(3)
        await android.hold()
        // Ten swipes up, four down, one up. The first goes out alone; the seven that come while its command
        // is out go out together in the next, and the seven that come while that one is out in the one after.
        let swipes = Array(repeating: true, count: 10) + Array(repeating: false, count: 4) + [true]
        volume.step(up: swipes[0])
        await rig.arrives(2)
        for up in swipes[1..<8] { volume.step(up: up) }
        await android.release()
        await rig.arrives(3)
        for up in swipes[8...] { volume.step(up: up) }
        await android.release()
        await rig.arrives(4)
        await android.letGo()
        await rig.until {
            let sent = await android.stepsSent()
            let idle = await android.isIdle
            let level = await android.level
            return sent == swipes.count && idle && level == 3 + 10 - 4 + 1 && volume.shown?.level == 10
        }
        let commands = await android.commands
        #expect(commands.map { $0.components(separatedBy: "adj-volume").count - 1 } == [0, 1, 7, 7])
        let steps = commands.flatMap { $0.split(separator: ";") }.map { $0.trimmingCharacters(in: .whitespaces) }
            .filter { $0.contains("adj-volume") }
        // Each swipe is one `adj-volume`, in the order of the swipes.
        #expect(steps == swipes.map { VolumeLevel.stepCommand(up: $0) })
    }

    @Test func swipesAtTheEndAreStillSentInOrder() async {
        // Up past the maximum then down: Android clamps each in turn, so the order matters.
        let rig = Rig(level: 14)
        let (volume, android) = (rig.volume, rig.android)
        await rig.confirm(14)
        for up in [true, true, true, false] { volume.step(up: up) }
        #expect(volume.shown?.level == 14)
        // Up, up, up, down from 14: Android clamps at 15 and ends at 14 only if the order is kept.
        await rig.until {
            let sent = await android.stepsSent()
            let idle = await android.isIdle
            return sent == 4 && idle
        }
        #expect(await android.level == 14)
        await rig.atRest(commands: 3)
        #expect(volume.shown?.level == 14)
        await android.letGo()
    }

    @Test func aReadNeverRunsBetweenAStepAndItsReadBack() async {
        let rig = Rig(level: 5)
        let (volume, android) = (rig.volume, rig.android)
        await android.hold()
        // A read is out, and a swipe, a read, a swipe and a read are asked for while it is.
        volume.refresh()
        await rig.arrives(1)
        volume.step(up: true)
        volume.refresh()
        volume.step(up: true)
        volume.refresh()
        await android.letGo()
        await rig.until { await android.isIdle(at: 7) && volume.shown?.level == 7 }
        #expect(await android.mostRunningAtOnce == 1)
        let commands = await android.commands
        #expect(commands.count == 2)
        // Each command that steps reads back in the same command, so a step is never without its read.
        for command in commands where command.contains("adj-volume") {
            #expect(command.hasSuffix(VolumeLevel.readCommand), "\(command)")
        }
    }

    @Test func aReadThatFindsAnotherLevelIsShownAndReported() async {
        let rig = Rig(level: 8)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(8)
        // Android's own volume changed meanwhile.
        await android.set(level: 12)
        await rig.confirm(12)
        #expect(events.list == [.changed(VolumeLevel(level: 12, maximum: 15))])
        #expect(volume.shown?.level == 12)
    }

    @Test func aReadThatAgreesIsNotReported() async {
        let rig = Rig(level: 8)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(8)
        volume.step(up: true)
        await rig.until { await android.isIdle(at: 9) }
        await rig.atRest(commands: 3)
        // The first read has nothing before it to differ from, and the step's answer is what was shown.
        #expect(events.list.isEmpty)
        #expect(volume.shown?.level == 9)
        await android.letGo()
    }

    @Test func aSwipeBeforeAnyReadShowsNothingUntilAndroidAnswers() async {
        let rig = Rig(level: 6)
        let (volume, android) = (rig.volume, rig.android)
        await android.hold()
        volume.step(up: true)
        #expect(volume.shown == nil)
        await rig.arrives(1)
        #expect(volume.shown == nil)
        await android.letGo()
        await rig.until { volume.shown?.level == 7 }
    }

    @Test func aSwipeBeforeAnyReadIsSaidWhenItsLevelIsConfirmed() async {
        let rig = Rig(level: 6)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        volume.step(up: true)
        await rig.until { volume.shown?.level == 7 }
        #expect(events.list == [.changed(VolumeLevel(level: 7, maximum: 15))])
        // The swipes that come after it, with a level shown, are not said twice.
        volume.step(up: true)
        await rig.until { await android.level == 8 }
        await rig.atRest(commands: 3)
        #expect(volume.shown?.level == 8)
        #expect(events.list == [.changed(VolumeLevel(level: 7, maximum: 15))])
        await android.letGo()
    }

    @Test func theFirstReadAloneIsNotSaid() async {
        let rig = Rig(level: 6)
        await rig.confirm(6)
        #expect(rig.events.list.isEmpty)
    }

    // MARK: A swipe made while a read is out

    @Test func aSwipeBehindAReadThatFailsIsReportedOnceAndNeverSent() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        // Landing on the key reads again; Android is slow and the read fails; a swipe comes meanwhile.
        await android.set(fails: true)
        await android.hold()
        volume.refresh()
        await rig.arrives(2)
        volume.step(up: true)
        await android.release()
        await rig.until { volume.isUnanswered }
        // The one read that follows is held, so that this is looked at before it comes through.
        await rig.arrives(3)
        #expect(events.list == [.unanswered])
        #expect(await android.stepsSent() == 0)
        #expect(volume.shown?.level == 9)
        await android.set()
        await android.letGo()
        await rig.until { !volume.isUnanswered }
        #expect(events.list == [.unanswered])
        #expect(await android.stepsSent() == 0)
    }

    @Test func aSwipeBehindTheFirstReadThatFailsOrIsNotUnderstoodIsReportedOnce() async {
        for (fails, garbage, empty) in [(true, false, false), (false, true, false), (false, false, true)] {
            let rig = Rig(level: 9)
            let (volume, android, events) = (rig.volume, rig.android, rig.events)
            let why = "fails \(fails), garbage \(garbage), empty \(empty)"
            await android.set(fails: fails, garbage: garbage, empty: empty)
            await android.hold()
            volume.refresh()
            await rig.arrives(1)
            volume.step(up: true)
            await android.release()
            await rig.until { volume.isUnanswered }
            // The read that follows is held, so that this is looked at before it comes through.
            await rig.arrives(2)
            #expect(events.list == [.unanswered], "\(why)")
            #expect(await android.stepsSent() == 0, "\(why)")
            #expect(volume.shown == nil, "\(why)")
            // The swipe is not carried over: the read that follows confirms a level and says nothing of it.
            await android.set()
            await android.letGo()
            await rig.until { volume.shown?.level == 9 && !volume.isUnanswered }
            #expect(events.list == [.unanswered], "\(why)")
            #expect(await android.stepsSent() == 0, "\(why)")
        }
    }

    @Test func aSwipeBehindAReadThatNeverReturnsIsReportedOnceAtTheDeadline() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await android.hold()
        volume.refresh()
        await rig.arrives(1)
        volume.step(up: false)
        await rig.runOutTheDeadline()
        await rig.until { volume.isUnanswered }
        #expect(events.list == [.unanswered])
        // The swipe was dropped with the read, not kept for the next command: the read that follows asks only for
        // the level.
        await rig.arrives(2)
        await android.letGo()
        await rig.until { volume.shown?.level == 9 && !volume.isUnanswered }
        #expect(events.list == [.unanswered])
        #expect(await android.stepsSent() == 0)
    }

    @Test func swipesBehindTheFirstReadAreConfirmedOnceWhenTheirLevelIsKnown() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await android.hold()
        volume.refresh()
        await rig.arrives(1)
        volume.step(up: true)
        volume.step(up: true)
        #expect(volume.shown == nil)
        await android.release()
        // The read that came first said 9; the swipes that waited go out, and nothing is said until they are done.
        await rig.arrives(2)
        #expect(events.list.isEmpty)
        await android.letGo()
        await rig.until { await android.isIdle(at: 11) }
        await rig.atRest(commands: 3)
        // They came to 11: that is said, once.
        #expect(events.list == [.changed(VolumeLevel(level: 11, maximum: 15))])
        #expect(volume.shown?.level == 11)
        await android.letGo()
    }

    @Test func aFailedReadWithNoSwipeIsStillSilentAfterAConfirmedLevel() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        await android.set(fails: true)
        await android.hold()
        volume.refresh()
        volume.refresh()
        await rig.arrives(2)
        await android.letGo()
        await rig.until { volume.isUnanswered }
        #expect(events.list.isEmpty)
    }

    // MARK: The guest does not answer

    @Test func aGuestThatThrowsLeavesTheLastConfirmedLevelAndSaysSoOnce() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        await android.set(fails: true)
        await android.hold()
        for _ in 0..<3 { volume.step(up: true) }
        await rig.arrives(2)
        await android.release()
        await rig.until { volume.isUnanswered }
        #expect(volume.shown?.level == 9, "the key shows a level Android never confirmed")
        // The steps behind the failed one were dropped, not sent late: one failure, one report. The read that
        // follows is held, so that this is looked at before it comes through.
        await rig.arrives(3)
        #expect(events.list == [.unanswered])
        #expect(await android.level == 9)
        await android.set()
        await android.letGo()
        await rig.until { !volume.isUnanswered }
        #expect(events.list == [.unanswered])
        #expect(await android.level == 9)
    }

    @Test func theSwipesBehindAFailedCommandAreDroppedNotSentLate() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        // The first swipe's command is out and slow, and fails; two more swipes arrive meanwhile.
        await android.set(fails: true)
        await android.hold()
        volume.step(up: true)
        await rig.arrives(2)
        volume.step(up: true)
        volume.step(up: true)
        await android.release()
        await rig.until { volume.isUnanswered }
        // Nothing was sent after the failure but the one read that follows it, and the failure was said once.
        await rig.arrives(3)
        #expect(await android.commands.count == 3)
        #expect(await android.commands.last == VolumeLevel.readCommand)
        #expect(events.list == [.unanswered])
        #expect(volume.shown?.level == 9)
        #expect(await android.level == 9)
        await android.set()
        await android.letGo()
        await rig.until { !volume.isUnanswered }
        #expect(await android.commands.count == 3)
        #expect(events.list == [.unanswered])
    }

    @Test func aReadThatFailsIsSilentAndKeepsTheLastLevel() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        // The key appears again, or VoiceOver comes to it, while Android is slow: nobody asked for a change.
        await android.set(fails: true)
        volume.refresh()
        await rig.until { volume.isUnanswered }
        #expect(events.list.isEmpty)
        #expect(volume.shown?.level == 9)
        // The state is kept for the next read.
        await android.set(fails: false)
        volume.refresh()
        await rig.until { !volume.isUnanswered }
        #expect(events.list.isEmpty)
    }

    @Test func aReadThatIsNotUnderstoodBeforeAnySwipeIsSilentToo() async {
        let rig = Rig(level: 9)
        await rig.android.set(garbage: true)
        rig.volume.refresh()
        await rig.until { rig.volume.isUnanswered }
        #expect(rig.events.list.isEmpty)
        #expect(rig.volume.shown == nil)
    }

    @Test func aGuestThatAnswersWithNothingItUnderstandsIsNoAnswer() async {
        let rig = Rig(level: 9)
        await rig.android.set(garbage: true)
        rig.volume.step(up: true)
        await rig.until { rig.volume.isUnanswered }
        #expect(rig.volume.shown == nil)
        #expect(rig.events.list == [.unanswered])
    }

    @Test func theNextSwipeTriesAgainAfterAFailure() async {
        let rig = Rig(level: 9)
        let (volume, android) = (rig.volume, rig.android)
        await rig.confirm(9)
        await android.set(fails: true)
        await android.hold()
        volume.step(up: true)
        await rig.arrives(2)
        await android.release()
        await rig.until { volume.isUnanswered }
        // The read that follows is held; the swipe waits behind it.
        await rig.arrives(3)
        await android.set(fails: false)
        volume.step(up: true)
        await android.letGo()
        // The failed step never reached Android's audio service, so the next one is the first.
        await rig.until { !volume.isUnanswered && volume.shown?.level == 10 && android.cancelled.value == 0 }
        await rig.until { await android.isIdle(at: 10) }
        #expect(await android.level == 10)
    }

    // MARK: The deadline

    @Test func aGuestThatNeverReturnsIsGivenUpOnAtTheDeadline() async {
        let rig = Rig(level: 9)
        let (volume, android, events, time) = (rig.volume, rig.android, rig.events, rig.time)
        await rig.confirm(9)
        await android.hold()
        volume.step(up: true)
        await rig.arrives(2)
        // The channel waits for exactly its deadline: a moment short of it is not enough.
        await rig.until { !time.sleeping.isEmpty }
        #expect(time.sleeping == [KeyBarVolume.deadline])
        #expect(time.advance(by: KeyBarVolume.deadline - .milliseconds(1)) == 0)
        #expect(!volume.isUnanswered)
        #expect(time.advance(by: .milliseconds(1)) == 1)
        await rig.until { volume.isUnanswered }
        #expect(volume.shown?.level == 9)
        #expect(events.list == [.unanswered])
        await android.letGo()
    }

    @Test func aCommandThatIsGivenUpOnIsCancelled() async {
        let rig = Rig(level: 9)
        let (volume, android) = (rig.volume, rig.android)
        await rig.confirm(9)
        await android.hold()
        volume.step(up: true)
        await rig.arrives(2)
        await rig.runOutTheDeadline()
        // It is cancelled before the channel says it is given up on.
        await rig.until { volume.isUnanswered }
        #expect(android.cancelled.value == 1)
    }

    @Test func aCommandThatIsAnsweredLeavesNoDeadlineRunning() async {
        let rig = Rig(level: 9)
        await rig.confirm(9)
        // Time passing after the answer is no business of the channel's.
        #expect(rig.time.advance(by: KeyBarVolume.deadline * 2) == 0)
        #expect(!rig.volume.isUnanswered)
        #expect(rig.volume.shown?.level == 9)
    }

    // MARK: A shell whose connection does not return

    @Test func aShellThatDoesNotReturnDoesNotHoldTheDeadline() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        let gate = Gate()
        await android.set(gate: gate)
        defer { gate.open() }
        volume.step(up: true)
        await rig.arrives(2)
        // The command is stuck for good, and cancelling it does nothing: the deadline still says so.
        await rig.runOutTheDeadline()
        await rig.until { volume.isUnanswered }
        #expect(events.list == [.unanswered])
        #expect(volume.shown?.level == 9)
    }

    @Test func theSwipesAfterTheDeadlineAreKeptAndGoOutOnlyWhenTheExpiredCommandIsOver() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        let gate = Gate()
        await android.set(gate: gate)
        defer { gate.open() }
        volume.step(up: true)
        await rig.arrives(2)
        await rig.runOutTheDeadline()
        await rig.until { volume.isUnanswered }
        // Two swipes after the deadline: kept, shown at once, and not sent while the first is still out.
        await android.set(gate: nil)
        volume.step(up: true)
        volume.step(up: true)
        // The level is not known, as the step that expired may have been carried out: the key keeps its level.
        #expect(volume.shown?.level == 9)
        await rig.giveTurns()
        // The expired command returns, late, having done its step; then the kept swipes go out, in one command.
        gate.open()
        await rig.arrives(3)
        await rig.atRest(commands: 4)
        #expect(await android.mostRunningAtOnce == 1)
        let commands = await android.commands
        #expect(commands.count == 4)
        let kept = commands.dropLast().last ?? ""
        #expect(kept.components(separatedBy: "adj-volume").count - 1 == 2, "\(kept)")
        #expect(await android.level == 12)
        #expect(volume.shown?.level == 12)
        #expect(!volume.isUnanswered)
        // The expired command was reported once, as it expired; what the kept swipes found is said as the change it is.
        #expect(events.list == [.unanswered, .changed(VolumeLevel(level: 12, maximum: 15))])
        await android.letGo()
    }

    @Test func whatAnExpiredCommandBringsIsNotTakenForTheLevelButIsReadOnce() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        let gate = Gate()
        await android.set(gate: gate)
        defer { gate.open() }
        volume.step(up: true)
        await rig.arrives(2)
        await rig.runOutTheDeadline()
        await rig.until { volume.isUnanswered }
        await android.set(gate: nil)
        await android.hold()
        gate.open()
        // It answers, late, with a level: the channel asks again only when that is over, and neither the key nor
        // what was said has changed for it.
        await rig.arrives(3)
        #expect(await android.level == 10)
        #expect(await android.commands.last == VolumeLevel.readCommand)
        #expect(volume.shown?.level == 9)
        #expect(volume.isUnanswered)
        #expect(events.list == [.unanswered])
        // The read that follows finds what the late step made of the level, and it is said, once.
        await android.letGo()
        await rig.until { volume.shown?.level == 10 && !volume.isUnanswered }
        #expect(events.list == [.unanswered, .changed(VolumeLevel(level: 10, maximum: 15))])
        await rig.giveTurns()
        #expect(await android.commands.count == 3)
    }

    // MARK: A step that Android carries out late

    @Test func aStepThatWasCarriedOutLateIsReadAndSaidAfterTheSentenceThatSaidItWasNot() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        // The shell gave up, and Android, being slow, took the step after all.
        await android.failNext(1, applying: true)
        volume.step(up: true)
        await rig.until { events.list.count == 2 }
        #expect(events.list == [.unanswered, .changed(VolumeLevel(level: 10, maximum: 15))])
        #expect(volume.shown?.level == 10)
        #expect(!volume.isUnanswered)
        await rig.giveTurns()
        #expect(await android.commands.count == 3, "one read follows, and no more")
    }

    @Test func aStepThatAndroidDidNotCarryOutIsNotSaidAgain() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        await android.failNext(1)
        volume.step(up: true)
        await rig.until { await android.commands.count == 3 && !volume.isUnanswered }
        #expect(events.list == [.unanswered])
        #expect(volume.shown?.level == 9)
        #expect(await android.level == 9)
    }

    // MARK: A guest that stays silent

    /// Runs the pause before the next read out, once the channel waits for it.
    private func letThePauseRunOut(_ rig: Rig) async {
        await rig.until { rig.time.sleeping == [KeyBarVolume.readPause] }
        rig.time.advance(by: KeyBarVolume.readPause)
    }

    @Test func aReadThatFailsAfterAnUnansweredStepIsAskedAgainAfterAPauseAndTheLateLevelIsSaidWithoutASwipe() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        // Android hangs: the step, the read that follows it and the next read all fail.
        await android.failNext(3)
        volume.step(up: true)
        await rig.arrives(3)
        await rig.until { rig.time.sleeping == [KeyBarVolume.readPause] }
        #expect(events.list == [.unanswered])
        #expect(volume.shown?.level == 9)
        await letThePauseRunOut(rig)
        await rig.arrives(4)
        await rig.until { rig.time.sleeping == [KeyBarVolume.readPause] }
        // Android carries the step out late, and answers the next read with the level it made.
        await android.set(level: 10)
        await letThePauseRunOut(rig)
        await rig.until { volume.shown?.level == 10 && !volume.isUnanswered }
        #expect(events.list == [.unanswered, .changed(VolumeLevel(level: 10, maximum: 15))])
        #expect(await android.commands.count == 5)
        // Nothing is waited for now, and nothing asks again.
        #expect(rig.time.sleeping.isEmpty)
        await rig.giveTurns()
        #expect(await android.commands.count == 5)
    }

    @Test func theReadIsAskedAgainOnlyUpToItsBoundAndNeverAfter() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        await android.set(fails: true)
        volume.step(up: true)
        // The step, the read that follows it, and a read after each pause.
        for retry in 1...KeyBarVolume.readRetries {
            if retry == KeyBarVolume.readRetries { await android.hold() }
            await letThePauseRunOut(rig)
            await rig.arrives(3 + retry)
        }
        await rig.until { rig.time.sleeping == [KeyBarVolume.deadline] }
        await android.letGo()
        await rig.until { !rig.time.sleeping.contains(KeyBarVolume.deadline) }
        await rig.giveTurns()
        #expect(rig.time.sleeping.isEmpty, "no pause is waited for once the tries are used up")
        #expect(await android.commands.count == 3 + KeyBarVolume.readRetries)
        #expect(events.list == [.unanswered])
        #expect(volume.isUnanswered)
        // The next read, when VoiceOver comes to the key again, tries again.
        await android.set()
        volume.refresh()
        await rig.until { !volume.isUnanswered }
        #expect(await android.commands.count == 4 + KeyBarVolume.readRetries)
        #expect(events.list == [.unanswered])
    }

    @Test func aSwipeStopsThePausesAndItsOwnCommandReadsTheLevel() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        await android.failNext(2)
        volume.step(up: true)
        await rig.until { rig.time.sleeping == [KeyBarVolume.readPause] }
        volume.step(up: true)
        // The pause is not waited out: the swipe's command carries the read, and Android answers it.
        await rig.until { !volume.isUnanswered }
        #expect(await android.commands.count == 4)
        #expect(rig.time.sleeping.isEmpty)
        // The first step was never carried out, the second was.
        #expect(volume.shown?.level == 10)
        #expect(events.list == [.unanswered, .changed(VolumeLevel(level: 10, maximum: 15))])
        rig.time.advance(by: .seconds(60))
        await rig.giveTurns()
        #expect(await android.commands.count == 4)
    }

    @Test func aReadThatIsUnderstoodStopsThePauses() async {
        let rig = Rig(level: 9)
        let (volume, android) = (rig.volume, rig.android)
        await rig.confirm(9)
        await android.failNext(2)
        volume.step(up: true)
        await rig.until { rig.time.sleeping == [KeyBarVolume.readPause] }
        // VoiceOver comes to the key again meanwhile, and Android answers.
        volume.refresh()
        await rig.until { !volume.isUnanswered }
        #expect(rig.time.sleeping.isEmpty)
        rig.time.advance(by: .seconds(60))
        await rig.giveTurns()
        #expect(await android.commands.count == 4)
    }

    @Test func theEndOfTheRunStopsThePauses() async {
        let rig = Rig(level: 9)
        let (volume, android) = (rig.volume, rig.android)
        await rig.confirm(9)
        await android.set(fails: true)
        volume.step(up: true)
        await rig.until { rig.time.sleeping == [KeyBarVolume.readPause] }
        let sent = await android.commands.count
        volume.end()
        #expect(rig.time.sleeping.isEmpty, "the pause is given up as the run ends")
        rig.time.advance(by: .seconds(60))
        await rig.giveTurns()
        #expect(await android.commands.count == sent)
    }

    @Test func twoSwipesWhileTheFirstIsOutAreOneSentenceWhetherItThrowsOrExpires() async {
        for expires in [false, true] {
            let rig = Rig(level: 9)
            let (volume, android, events) = (rig.volume, rig.android, rig.events)
            await rig.confirm(9)
            await android.hold()
            if !expires { await android.set(fails: true) }
            volume.step(up: true)
            await rig.arrives(2)
            volume.step(up: true)
            if expires { await rig.runOutTheDeadline() } else { await android.release() }
            await rig.until { volume.isUnanswered }
            await rig.arrives(3)
            #expect(events.list == [.unanswered], "expires \(expires)")
            // Neither swipe was kept for later: the guest was asked for the level and for nothing more.
            #expect(await android.commands.last == VolumeLevel.readCommand, "expires \(expires)")
            await android.set()
            await android.letGo()
            await rig.until { !volume.isUnanswered }
            #expect(events.list == [.unanswered], "expires \(expires)")
        }
    }

    @Test func aSwipeMadeWhileTheLevelIsNotKnownDoesNotAddToAStaleLevel() async {
        let rig = Rig(level: 9)
        let (volume, android, events) = (rig.volume, rig.android, rig.events)
        await rig.confirm(9)
        // The step gave out, and Android took it all the same: it stands at 10 while the key says 9.
        await android.hold()
        await android.failNext(1, applying: true)
        volume.step(up: true)
        await rig.arrives(2)
        await android.release()
        await rig.until { volume.isUnanswered }
        await rig.arrives(3)
        #expect(await android.level == 10)
        // A swipe now would show 10 on top of 9. It shows what the key showed, and is sent.
        volume.step(up: true)
        #expect(volume.shown?.level == 9)
        await android.letGo()
        await rig.until { await android.isIdle(at: 11) }
        await rig.atRest(commands: 5)
        // The sentence said the step was not carried out; the level that the two came to is said once.
        #expect(events.list == [.unanswered, .changed(VolumeLevel(level: 11, maximum: 15))])
        #expect(volume.shown?.level == 11)
        #expect(!volume.isUnanswered)
        await android.letGo()
    }

    // MARK: The run is over

    @Test func endingTheChannelWhileACommandIsOutLetsItGoAtOnce() async {
        let rig = Rig(level: 9)
        let (volume, android) = (rig.volume, rig.android)
        await rig.confirm(9)
        await android.hold()
        volume.step(up: true)
        await rig.arrives(2)
        volume.end()
        volume.step(up: true)
        // The command that was out is given up on at once, not at the deadline, which the clock has not reached.
        await rig.until { android.cancelled.value == 1 }
        #expect(await android.commands.count == 2)
        #expect(volume.shown?.level == 10, "the swipe made before the end stays shown; none after it is taken")
        await android.letGo()
    }

    @Test func aSwipeAfterTheRunIsOverChangesNothingTheKeyShows() async {
        let rig = Rig(level: 9)
        let (volume, android) = (rig.volume, rig.android)
        await rig.confirm(9)
        volume.end()
        volume.step(up: true)
        #expect(volume.shown?.level == 9)
        await rig.giveTurns()
        #expect(await android.commands.count == 1)
        #expect(await android.level == 9)
    }

    @Test func nothingIsSentOnceTheRunIsOver() async {
        let rig = Rig(level: 9)
        let (volume, android) = (rig.volume, rig.android)
        volume.end()
        volume.step(up: true)
        volume.refresh()
        await rig.giveTurns()
        #expect(await android.commands.isEmpty)
        #expect(volume.shown == nil)
    }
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
