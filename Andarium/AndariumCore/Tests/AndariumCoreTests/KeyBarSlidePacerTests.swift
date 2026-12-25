// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// A clock that stands still until the test moves it.
private final class ManualTime: @unchecked Sendable {
    private struct Sleeper {
        let id: Int
        let span: Duration
        let wake: Duration
        let continuation: CheckedContinuation<Void, Error>
    }

    private let lock = NSLock()
    private let base = ContinuousClock.now
    private var elapsed = Duration.zero
    private var issued = 0
    private var sleepers: [Sleeper] = []

    var sinceStart: Duration { lock.withLock { elapsed } }
    var now: ContinuousClock.Instant { base.advanced(by: sinceStart) }
    var sleeping: Int { lock.withLock { sleepers.count } }
    /// The span the one sleeper asked for.
    var span: Duration? { lock.withLock { sleepers.first?.span } }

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
                sleepers.append(Sleeper(id: id, span: span, wake: elapsed + span, continuation: continuation))
                lock.unlock()
            }
        } onCancel: {
            let gone = lock.withLock { () -> Sleeper? in
                guard let at = sleepers.firstIndex(where: { $0.id == id }) else { return nil }
                return sleepers.remove(at: at)
            }
            gone?.continuation.resume(throwing: CancellationError())
        }
    }

    /// Time that passes before what is due has run, as on a busy main actor.
    func moveWithoutWaking(by span: Duration) { lock.withLock { elapsed += span } }

    func move(by span: Duration) {
        let due = lock.withLock { () -> [Sleeper] in
            elapsed += span
            let due = sleepers.filter { $0.wake <= elapsed }
            sleepers.removeAll { $0.wake <= elapsed }
            return due
        }
        for sleeper in due { sleeper.continuation.resume() }
    }
}

/// Android's media volume and the rule of its keys (`VolumeController.suppressAdjustment` of AOSP's
/// `AudioService`): while nothing plays, a key that finds the panel hidden shows it and moves nothing, and so
/// does every key of the long press timeout that follows. The panel goes 3 seconds after the last key.
@MainActor
private final class AndroidVolume {
    let time: ManualTime
    var level: Int
    var maximum = 15
    var timeout = Duration.milliseconds(500)
    var playing = false
    /// Every key that came, up true.
    private(set) var keys: [Bool] = []
    private var shownUntil = Duration.zero
    private var droppedUntil = Duration.zero

    init(_ time: ManualTime, level: Int) {
        self.time = time
        self.level = level
    }

    func showPanel() { shownUntil = time.sinceStart + .seconds(3) }
    /// As a touch on Android's screen does.
    func dismissPanel() { shownUntil = time.sinceStart }

    func key(up: Bool) {
        keys.append(up)
        let now = time.sinceStart
        var drops = false
        if !playing {
            if now >= shownUntil { droppedUntil = now + timeout }
            drops = now < droppedUntil
        }
        shownUntil = now + .seconds(3)
        if !drops { level = max(0, min(maximum, level + (up ? 1 : -1))) }
    }
}

private final class SettingShell: GuestShell, @unchecked Sendable {
    private let lock = NSLock()
    private let answer: String?
    private var asked: [String] = []

    /// `answer` is what the guest prints; nil is a guest that does not answer.
    init(_ answer: String?) { self.answer = answer }

    var commands: [String] { lock.withLock { asked } }

    struct Unanswered: Error {}

    func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
        lock.withLock { asked.append(command) }
        guard let answer else { throw Unanswered() }
        return GuestShellOutput(text: answer, exitCode: 0)
    }
}

@MainActor
struct KeyBarSlidePacerTests {
    private let here = CGPoint(x: 20, y: 50)
    private let there = CGPoint(x: 24, y: 44)

    private struct Rig {
        let time = ManualTime()
        let android: AndroidVolume
        let pacer: KeyBarSlidePacer
        let shell: SettingShell

        @MainActor
        init(level: Int = 9, setting: String? = "null") {
            let time = self.time
            android = AndroidVolume(time, level: level)
            shell = SettingShell(setting)
            pacer = KeyBarSlidePacer(sleep: { try await time.sleep($0) }, now: { time.now })
        }

        /// The pacer is told what plays as Android knows it, unless `plays` says otherwise.
        @MainActor
        func take(_ steps: Int, from start: CGPoint, plays: Bool? = nil) {
            let android = android
            pacer.take(steps, from: start, plays: plays ?? android.playing, shell: shell) { android.key(up: $0) }
        }

        struct InVain: Error {}

        /// Waits until `done`, and ends the test where that never holds.
        @MainActor
        func wait(until done: () -> Bool) async throws {
            for _ in 0..<5_000 {
                if done() { return }
                try await Task.sleep(for: .milliseconds(1))
            }
            throw InVain()
        }

        /// Gives what should not happen the time to happen.
        @MainActor
        func idle() async throws {
            for _ in 0..<50 { try await Task.sleep(for: .milliseconds(1)) }
        }

        /// Moves the clock under the wait a slide began, then on through the gaps of the keys that follow.
        @MainActor
        func pass(_ span: Duration) async throws {
            try await wait { time.sleeping > 0 }
            time.move(by: span)
            try await wait { time.sleeping > 0 || pacer.waiting == nil }
            while time.span == KeyBarSlidePacer.spacing { try await next() }
        }

        /// One gap: the next owed key.
        @MainActor
        func next() async throws {
            let keys = android.keys.count
            time.move(by: KeyBarSlidePacer.spacing)
            try await wait { android.keys.count > keys && (time.sleeping > 0 || pacer.waiting == nil) }
        }
    }

    @Test func theModelDropsWhatAndroidDrops() async throws {
        // Five keys at once, as the slide sent them before: Android moves nothing.
        let time = ManualTime()
        let android = AndroidVolume(time, level: 9)
        for _ in 0..<5 {
            android.key(up: true)
            time.move(by: .milliseconds(12))
        }
        #expect(android.level == 9)
    }

    @Test func aQuickSlideOfFiveStepsMovesFive() async throws {
        let rig = Rig()
        var slide = KeyBarSlide()
        // 80 points in 60 ms, seen six times.
        for travel in [CGFloat(4), 12, 30, 46, 62, 80] {
            rig.take(slide.steps(for: travel, from: here), from: here)
            rig.time.move(by: .milliseconds(12))
        }
        // One key each way shows the panel and moves nothing.
        #expect(rig.android.keys == [true, false])
        #expect(rig.android.level == 9)
        try await rig.pass(.seconds(1))
        #expect(rig.android.keys == [true, false, true, true, true, true, true])
        #expect(rig.android.level == 14)
        #expect(rig.shell.commands == [KeyBarSlidePacer.timeoutCommand])
    }

    @Test func theOwedKeysGoOneByOne() async throws {
        let rig = Rig(level: 0)
        rig.android.maximum = 40
        rig.take(20, from: here)
        try await rig.wait { rig.time.sleeping > 0 }
        rig.time.move(by: .milliseconds(650))
        try await rig.wait { rig.time.sleeping > 0 }
        for sent in 1...20 {
            #expect(rig.android.keys.count == 2 + sent)
            if sent < 20 { try await rig.next() }
        }
        #expect(rig.android.level == 20)
        #expect(rig.pacer.waiting == nil)
    }

    @Test func stepsCountedWhileKeysGoJoinThem() async throws {
        let rig = Rig()
        rig.take(3, from: here)
        try await rig.wait { rig.time.sleeping > 0 }
        rig.time.move(by: .milliseconds(650))
        try await rig.wait { rig.time.sleeping > 0 }
        rig.take(2, from: here)
        #expect(rig.android.level == 10)
        for _ in 0..<4 { try await rig.next() }
        #expect(rig.pacer.waiting == nil)
        #expect(rig.android.level == 14)
    }

    @Test func nothingGoesBeforeAndroidTakesKeys() async throws {
        let rig = Rig()
        rig.take(3, from: here)
        try await rig.pass(.milliseconds(649))
        #expect(rig.android.keys == [true, false])
        try await rig.pass(.milliseconds(1))
        #expect(rig.android.level == 12)
    }

    @Test func theSameSlideGoesOnAtOnce() async throws {
        let rig = Rig()
        rig.take(1, from: here)
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == 10)
        rig.take(2, from: here)
        #expect(rig.android.level == 11)
        try await rig.wait { rig.time.sleeping > 0 }
        try await rig.next()
        #expect(rig.android.level == 12)
        rig.time.move(by: .milliseconds(1_900))
        rig.take(-1, from: here)
        #expect(rig.android.level == 11)
        #expect(rig.android.keys.count == 6)
    }

    @Test func aTouchHeldUntilThePanelMayBeGoneShowsItAgain() async throws {
        let rig = Rig()
        rig.take(1, from: here)
        try await rig.pass(.seconds(1))
        rig.time.move(by: .seconds(4))
        rig.take(2, from: here)
        #expect(rig.android.keys.suffix(2) == [true, false])
        #expect(rig.android.level == 10)
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == 12)
    }

    @Test func anotherTouchShowsThePanelAgain() async throws {
        let rig = Rig()
        rig.take(1, from: here)
        try await rig.pass(.seconds(1))
        // The panel was dismissed by a touch elsewhere: Android drops keys again.
        rig.time.move(by: .seconds(4))
        rig.take(-3, from: there)
        #expect(rig.android.keys.suffix(2) == [false, true])
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == 7)
    }

    @Test func aTouchSoonAfterAnotherShowsThePanelAgain() async throws {
        let rig = Rig()
        rig.take(1, from: here)
        try await rig.pass(.seconds(1))
        rig.time.move(by: .milliseconds(100))
        rig.android.dismissPanel()
        rig.take(2, from: there)
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == 12)
    }

    @Test func withThePanelUpTheTwoKeysCancel() async throws {
        let rig = Rig()
        rig.android.showPanel()
        rig.take(2, from: here)
        #expect(rig.android.level == 9)
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == 11)
    }

    @Test func whileSomethingPlaysTheStepsGoAtOnce() async throws {
        let rig = Rig()
        rig.android.playing = true
        var slide = KeyBarSlide()
        for travel in [CGFloat(4), 12, 30, 46, 62, 80] {
            rig.take(slide.steps(for: travel, from: here), from: here)
            rig.time.move(by: .milliseconds(12))
        }
        // Every counted step, as it is counted: no keys of the panel's own, nothing waited for and no setting read.
        #expect(rig.android.keys == [true, true, true, true, true])
        #expect(rig.android.level == 14)
        #expect(rig.pacer.waiting == nil)
        try await rig.idle()
        #expect(rig.time.sleeping == 0 && rig.shell.commands.isEmpty)
        rig.take(-3, from: there)
        #expect(rig.android.keys.suffix(3) == [false, false, false])
        #expect(rig.android.level == 11)
    }

    @Test func somethingThatStartsToPlayWhileTheStepsWaitTakesThemAtOnce() async throws {
        let rig = Rig()
        rig.take(3, from: here)
        try await rig.wait { rig.time.sleeping > 0 }
        #expect(rig.android.keys == [true, false])
        rig.time.move(by: .milliseconds(100))
        rig.android.playing = true
        rig.take(1, from: here)
        // The first of them at once, and none of them waits out Android's timeout.
        #expect(rig.android.level == 10)
        for _ in 0..<3 {
            try await rig.wait { rig.time.span == KeyBarSlidePacer.spacing }
            try await rig.next()
        }
        #expect(rig.android.level == 13)
        #expect(rig.pacer.waiting == nil)
        // The wait that was given up sends nothing later.
        rig.time.move(by: .seconds(1))
        try await rig.idle()
        #expect(rig.android.keys.count == 6)
    }

    @Test func stepsThatPlayFindBeingSentAreFollowedByTheirs() async throws {
        let rig = Rig()
        rig.take(3, from: here)
        try await rig.wait { rig.time.sleeping > 0 }
        rig.time.move(by: .milliseconds(650))
        try await rig.wait { rig.time.sleeping > 0 }
        rig.take(2, from: here, plays: true)
        #expect(rig.android.level == 10)
        for _ in 0..<4 { try await rig.next() }
        #expect(rig.pacer.waiting == nil)
        #expect(rig.android.level == 14)
    }

    @Test func somethingThatStopsToPlayDuringASlideLeavesThePanelUp() async throws {
        let rig = Rig()
        rig.android.playing = true
        rig.take(2, from: here)
        rig.time.move(by: .milliseconds(100))
        rig.android.playing = false
        rig.take(2, from: here)
        // The keys that went showed the panel: these go at once, with none of their own.
        #expect(rig.android.level == 12)
        try await rig.wait { rig.time.sleeping > 0 }
        try await rig.next()
        #expect(rig.android.keys == [true, true, true, true])
        #expect(rig.android.level == 13)
    }

    @Test func aSlideOfANewTouchAfterWhatPlayedStoppedShowsThePanel() async throws {
        let rig = Rig()
        rig.android.playing = true
        rig.take(2, from: here)
        rig.time.move(by: .seconds(4))
        rig.android.playing = false
        rig.take(2, from: there)
        #expect(rig.android.keys.suffix(2) == [true, false])
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == 13)
    }

    /// The host says something plays for the seconds after a player stopped, in which Android drops keys again.
    @Test func aWrongWordOfSomethingPlayingLosesTheKeysSentAtOnce() {
        let rig = Rig()
        rig.take(5, from: here, plays: true)
        #expect(rig.android.keys.count == 5)
        #expect(rig.android.level == 9)
    }

    @Test func stepsThatAreLateStayBehindWhenSomethingPlays() async throws {
        let rig = Rig()
        rig.take(5, from: here)
        try await rig.wait { rig.time.sleeping > 0 }
        rig.time.moveWithoutWaking(by: .seconds(30))
        rig.android.playing = true
        rig.take(1, from: there)
        #expect(rig.android.keys == [true, false, true])
        // Nothing of the late steps is owed.
        #expect(rig.pacer.waiting == nil)
    }

    @Test func somethingPlaysWhereASoundWasHeardJustNowOrTheSessionOfARunningOutputPlays() {
        for runs in [false, true] {
            for heard in [false, true] {
                for session in [false, true] {
                    let plays = KeyBarSlidePacer.somethingPlays(
                        outputRuns: runs, heard: heard, sessionPlays: session)
                    #expect(plays == (heard || (runs && session)), "\(runs) \(heard) \(session)")
                }
            }
        }
        // An output that only runs on after its last sound plays nothing: the steps are paced.
        #expect(!KeyBarSlidePacer.somethingPlays(outputRuns: true, heard: false, sessionPlays: false))
        // A player at volume 0 is heard by nothing, and its session says it plays; a session alone does not.
        #expect(KeyBarSlidePacer.somethingPlays(outputRuns: true, heard: false, sessionPlays: true))
        #expect(!KeyBarSlidePacer.somethingPlays(outputRuns: false, heard: false, sessionPlays: true))
        #expect(KeyBarSlidePacer.somethingPlays(outputRuns: false, heard: true, sessionPlays: false))
        // Android looks back half a second.
        #expect(KeyBarSlidePacer.heardWindow == .milliseconds(500))
    }

    @Test(arguments: [(15, 2, 15), (0, -2, 0)])
    func atTheEndOfTheScaleTheStepsMakeGoodTheSecondKey(level: Int, steps: Int, end: Int) async throws {
        let rig = Rig(level: level)
        rig.android.showPanel()
        rig.take(steps, from: here)
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == end)
    }

    @Test func slidingBackBeforeTheStepsGoTakesThemBack() async throws {
        let rig = Rig()
        rig.take(3, from: here)
        rig.take(-1, from: here)
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == 11)
    }

    @Test func quickSlidesAddUp() async throws {
        let rig = Rig(level: 2)
        for start in [here, there, here, there] {
            rig.take(3, from: start)
            rig.time.move(by: .milliseconds(100))
        }
        #expect(rig.android.keys == [true, false])
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == 14)
        // The last of them is the touch the panel is up for.
        rig.take(1, from: there)
        #expect(rig.android.level == 15)
    }

    @Test func aLongerTouchAndHoldDelayIsWaitedOut() async throws {
        let rig = Rig(setting: "1500\n")
        rig.android.timeout = .milliseconds(1_500)
        rig.take(4, from: here)
        // The read is in before the first wait is over, which the wait then makes longer.
        try await rig.wait { rig.pacer.timeout == .milliseconds(1_500) }
        try await rig.pass(.milliseconds(650))
        #expect(rig.android.keys == [true, false])
        try await rig.pass(.milliseconds(1_000))
        #expect(rig.android.level == 13)
    }

    @Test(arguments: [nil, "", "cmd: Failure"] as [String?])
    func aSettingThatCannotBeReadLeavesTheDefault(answer: String?) async throws {
        let rig = Rig(setting: answer)
        rig.take(4, from: here)
        try await rig.wait { !rig.shell.commands.isEmpty }
        try await rig.idle()
        try await rig.pass(.milliseconds(650))
        #expect(rig.android.level == 13)
    }

    @Test func withNoShellTheDefaultStands() async throws {
        let rig = Rig()
        let android = rig.android
        rig.pacer.take(4, from: here, plays: false, shell: nil) { android.key(up: $0) }
        try await rig.pass(.milliseconds(650))
        #expect(rig.android.level == 13)
    }

    @Test func stepsThatCouldNotGoInTimeAreDropped() async throws {
        let rig = Rig()
        rig.take(5, from: here)
        // The application was suspended: the wait ends long after it was due.
        try await rig.wait { rig.time.sleeping > 0 }
        rig.time.move(by: .seconds(30))
        try await rig.idle()
        #expect(rig.android.keys == [true, false])
        // The next slide is as any other.
        rig.take(1, from: there)
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == 10)
    }

    @Test func aSlideDoesNotCarryStepsThatAreLate() async throws {
        let rig = Rig()
        rig.take(5, from: here)
        try await rig.wait { rig.time.sleeping > 0 }
        // The clock is past what the wait allows but the wait has not run yet.
        rig.time.moveWithoutWaking(by: .seconds(30))
        rig.take(1, from: there)
        try await rig.pass(.seconds(1))
        #expect(rig.android.level == 10)
    }

    /// The application is suspended between one owed key and the next: what is left goes up to the same lateness as
    /// after the first wait, and stays behind past it.
    @Test(arguments: [(Duration.zero, true), (.milliseconds(1), false), (.seconds(600), false)])
    func theRestOfTheStepsIsDroppedWhenItComesTooLate(over: Duration, goes: Bool) async throws {
        let rig = Rig()
        rig.take(5, from: here)
        try await rig.wait { rig.time.sleeping > 0 }
        rig.time.move(by: .milliseconds(650))
        try await rig.wait { rig.time.span == KeyBarSlidePacer.spacing }
        #expect(rig.android.keys == [true, false, true])
        rig.time.move(by: KeyBarSlidePacer.spacing + KeyBarSlidePacer.lateness + over)
        try await rig.wait { rig.time.sleeping > 0 || rig.pacer.waiting == nil }
        #expect(rig.android.keys.count == (goes ? 4 : 3))
        #expect((rig.pacer.waiting == nil) == !goes)
        rig.pacer.cancel()
    }

    @Test(arguments: [false, true])
    func stepsThatComeAfterALateRestDoNotCarryIt(playing: Bool) async throws {
        let rig = Rig()
        rig.take(5, from: here)
        try await rig.wait { rig.time.sleeping > 0 }
        rig.time.move(by: .milliseconds(650))
        try await rig.wait { rig.time.span == KeyBarSlidePacer.spacing }
        // The clock is past what the next key allows, and the sleep has not ended yet.
        rig.time.moveWithoutWaking(by: .seconds(30))
        rig.android.playing = playing
        rig.take(-2, from: there)
        if playing {
            try await rig.wait { rig.time.span == KeyBarSlidePacer.spacing }
            try await rig.next()
        } else {
            try await rig.pass(.seconds(1))
        }
        #expect(rig.pacer.waiting == nil)
        // The first step of the old slide went, and nothing of its other four.
        #expect(rig.android.keys == [true, false, true] + (playing ? [] : [false, true]) + [false, false])
    }

    @Test func nothingGoesOnceTheKeyIsGone() async throws {
        let rig = Rig()
        rig.take(3, from: here)
        try await rig.wait { rig.time.sleeping > 0 }
        rig.pacer.cancel()
        try await rig.wait { rig.time.sleeping == 0 }
        rig.time.move(by: .seconds(1))
        try await rig.idle()
        #expect(rig.android.keys == [true, false])
    }

    @Test func aTouchThatCountedNothingSendsNothing() {
        let rig = Rig()
        rig.take(0, from: here)
        #expect(rig.android.keys.isEmpty)
    }

    @Test func theSettingSaysItsMilliseconds() {
        #expect(KeyBarSlidePacer.timeout(from: "null\n") == .milliseconds(500))
        #expect(KeyBarSlidePacer.timeout(from: "400\n") == .milliseconds(400))
        #expect(KeyBarSlidePacer.timeout(from: "1500") == .milliseconds(1_500))
        #expect(KeyBarSlidePacer.timeout(from: "600000") == KeyBarSlidePacer.longestPress)
        #expect(KeyBarSlidePacer.timeout(from: "-5") == nil)
        #expect(KeyBarSlidePacer.timeout(from: "Error: no") == nil)
    }
}
