// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// What `cmd audio set-hardening disable` printed in the shell of an Android 17 guest that took it: one line, and
/// a zero status.
private let appliedText = "calling AudioManager.setHardeningOverride(HARDENING_DISABLE)\n"

/// What the command framework prints for a call that threw: the call's line on stdout, as the command prints it before
/// calling Android, and the exception on stderr, with the status of a command that did not finish (255).
private let exceptionText = """
    Exception occurred while executing 'set-hardening':
    java.lang.SecurityException: Permission Denial
    \tat com.android.server.audio.AudioService.setHardeningOverride(AudioService.java:1)

    """

private let applied = GuestShellOutput(text: appliedText, exitCode: 0)
private let refusedResult = ShellResult(stdout: Data(appliedText.utf8), stderr: Data(exceptionText.utf8), exitCode: 255)
private let refused = AudioHardening.output(of: refusedResult)

/// The guest's shell as a script: each command takes the next step, and the last step repeats. A step either
/// answers or fails to reach the guest.
private final class ScriptedShell: @unchecked Sendable {
    enum Step: Sendable {
        case answer(GuestShellOutput)
        case unreachable
        /// Parks the command until `release` says what it ends with.
        case parked
        /// Waits as a connect does on a guest that stands still, until the command is cancelled.
        case hangs
    }

    struct Unreachable: Error {}

    private let lock = NSLock()
    private var steps: [Step]
    private var parked: [CheckedContinuation<GuestShellOutput, Error>] = []
    private(set) var commands: [String] = []
    private(set) var limits: [Duration] = []
    private let hanging = Parking()

    init(_ steps: [Step]) { self.steps = steps }

    var count: Int { lock.withLock { commands.count } }
    /// How many hanging commands ended because they were cancelled.
    var cancelled: Int { hanging.cancelCount }
    var hangingCount: Int { hanging.parkedCount }
    var parkedCount: Int { lock.withLock { parked.count } }

    func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
        let step = lock.withLock { () -> Step in
            commands.append(command)
            limits.append(limit)
            return steps.count > 1 ? steps.removeFirst() : steps[0]
        }
        switch step {
        case let .answer(output): return output
        case .unreachable: throw Unreachable()
        case .parked:
            return try await withCheckedThrowingContinuation { continuation in
                lock.withLock { parked.append(continuation) }
            }
        case .hangs:
            try await hanging.park()
            throw Unreachable()
        }
    }

    /// Ends the parked commands with `result`.
    func release(_ result: Result<GuestShellOutput, Error>) {
        let all = lock.withLock { () -> [CheckedContinuation<GuestShellOutput, Error>] in
            defer { parked = [] }
            return parked
        }
        for continuation in all { continuation.resume(with: result) }
    }
}

/// Waits that end only when cancelled or released: a connect that a guest standing still never answers, a sleep
/// between two attempts that a test looks at.
private final class Parking: @unchecked Sendable {
    private let lock = NSLock()
    private var waiting: [Int: CheckedContinuation<Void, Error>] = [:]
    private var cancelledIDs = Set<Int>()
    private var next = 0
    private(set) var cancelCount = 0

    var parkedCount: Int { lock.withLock { waiting.count } }

    func park() async throws {
        let id = lock.withLock { () -> Int in
            next += 1
            return next
        }
        try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Void, Error>) in
                let cancelledAlready = lock.withLock { () -> Bool in
                    if cancelledIDs.contains(id) { return true }
                    waiting[id] = continuation
                    return false
                }
                if cancelledAlready { continuation.resume(throwing: CancellationError()) }
            }
        } onCancel: {
            let continuation = lock.withLock { () -> CheckedContinuation<Void, Error>? in
                cancelCount += 1
                cancelledIDs.insert(id)
                return waiting.removeValue(forKey: id)
            }
            continuation?.resume(throwing: CancellationError())
        }
    }

    func releaseAll() {
        let all = lock.withLock { () -> [CheckedContinuation<Void, Error>] in
            defer { waiting = [:] }
            return Array(waiting.values)
        }
        for continuation in all { continuation.resume() }
    }
}

/// The guest's running clock and its waits, in virtual time: a wait is over at once and moves the clock, unless the
/// test parks the waits (`parkWaits`), which it then releases or the machine cancels. The clock stands still while
/// `paused`, as the run clock does.
private final class VirtualTime: @unchecked Sendable {
    private let lock = NSLock()
    private var elapsed = Duration.zero
    private var held = false
    private(set) var waits: [Duration] = []
    private let parking = Parking()
    var parkWaits = false

    var now: Duration { lock.withLock { elapsed } }
    var paused: Bool { lock.withLock { held } }
    var parkedWaits: Int { parking.parkedCount }
    var cancelledWaits: Int { parking.cancelCount }

    func setPaused(_ value: Bool) { lock.withLock { held = value } }
    func releaseWaits() { parking.releaseAll() }

    func sleep(_ duration: Duration) async throws {
        lock.withLock { waits.append(duration) }
        if parkWaits { try await parking.park() }
        lock.withLock { elapsed += duration }
        try Task.checkCancellation()
        await Task.yield()
    }
}

private final class Console: @unchecked Sendable {
    private let lock = NSLock()
    private var written: [String] = []
    var lines: [String] { lock.withLock { written } }
    func write(_ line: String) { lock.withLock { written.append(line) } }
}

private struct Rig {
    let shell: ScriptedShell
    let time: VirtualTime
    let console: Console
    let hardening: AudioHardeningOff

    init(_ steps: [ScriptedShell.Step], parkWaits: Bool = false, startsPaused: Bool = false) {
        let shell = ScriptedShell(steps)
        let time = VirtualTime()
        time.parkWaits = parkWaits
        time.setPaused(startsPaused)
        let console = Console()
        self.shell = shell
        self.time = time
        self.console = console
        hardening = AudioHardeningOff(
            now: { time.now }, isPaused: { time.paused }, sleep: { try await time.sleep($0) },
            report: { console.write($0) })
    }

    /// Android reports a boot's completion.
    func boot() {
        let shell = shell
        hardening.guestBooted(shell: { try await shell.run($0, limit: $1) })
    }

    /// The host holds the guest still, as the run clock says to whoever watches it.
    func pause() {
        time.setPaused(true)
        hardening.guestPaused()
    }

    func resume() {
        time.setPaused(false)
        hardening.guestResumed()
    }
}

private func eventually(_ condition: () -> Bool) async -> Bool {
    // A bound only for a test that fails: a loaded host takes long over the 85 attempts of a refused boot.
    let deadline = ContinuousClock.now + .seconds(60)
    while !condition(), ContinuousClock.now < deadline {
        try? await Task.sleep(for: .milliseconds(2))
    }
    return condition()
}

struct AudioHardeningAnswerTests {
    @Test func theCommandIsTheShellsOwn() {
        #expect(AudioHardening.disableCommand == "cmd audio set-hardening disable")
    }

    @Test func theLineTheCommandPrintsWithAZeroStatusIsSuccess() {
        #expect(AudioHardening.answer(applied) == .off)
    }

    @Test func aRefusalAsTheShellGivesItIsReadFromBothStreamsAndItsReasonCarriesTheExceptionsText() {
        // The call's line on stdout, the exception on stderr, status 255: what a command that threw leaves.
        guard case let .stays(reason) = AudioHardening.answer(refused) else {
            Issue.record("a refusal was read as success")
            return
        }
        #expect(reason.hasPrefix("exit 255, Exception occurred while executing 'set-hardening': | java.lang.SecurityException"),
                "\(reason)")
        #expect(!reason.contains("no text"))
    }

    @Test func anExceptionOnEitherStreamIsNotSuccessWhateverTheStatus() {
        // A status of zero with the call's line on stdout and the exception on stderr: only the streams tell.
        let split = AudioHardening.output(
            of: ShellResult(stdout: Data(appliedText.utf8), stderr: Data(exceptionText.utf8), exitCode: 0))
        #expect(AudioHardening.answer(split) != .off, "an exception on stderr was read as success")
        #expect(AudioHardening.answer(GuestShellOutput(text: appliedText + exceptionText, exitCode: 0)) != .off)
        // Stdout alone is what the old reading saw.
        #expect(AudioHardening.answer(GuestShellOutput(text: appliedText, exitCode: 0)) == .off)
    }

    @Test func theCallsLineMustBeALineOfItsOwnNotPartOfADiagnostic() {
        let diagnostic = "Error: unexpected state while calling AudioManager.setHardeningOverride(HARDENING_DISABLE) failed\n"
        #expect(AudioHardening.answer(GuestShellOutput(text: diagnostic, exitCode: 0)) != .off)
        // The short form the first reading accepted is not the line either.
        let short = "setHardeningOverride(HARDENING_DISABLE)\n"
        #expect(AudioHardening.answer(GuestShellOutput(text: short, exitCode: 0)) != .off)
        // Line ends and spaces around the line are not part of it.
        #expect(AudioHardening.answer(GuestShellOutput(text: "  \(appliedText.dropLast())  \r\n", exitCode: 0)) == .off)
    }

    @Test func theStreamsAreJoinedOnALineOfTheirOwn() {
        let joined = AudioHardening.output(
            of: ShellResult(stdout: Data("one".utf8), stderr: Data("two\n".utf8), exitCode: 3))
        #expect(joined == GuestShellOutput(text: "one\ntwo\n", exitCode: 3))
        #expect(AudioHardening.output(of: ShellResult(stdout: Data("a\n".utf8), exitCode: nil))
            == GuestShellOutput(text: "a\n", exitCode: nil))
        #expect(AudioHardening.output(of: ShellResult(stderr: Data("e".utf8), exitCode: 1)).text == "e")
    }

    @Test func aNonZeroStatusIsNotSuccessAndTheReasonKeepsTheFirstLineThatIsNotTheCall() {
        let bad = GuestShellOutput(text: "Error: invalid hardening mode: bogus\n", exitCode: 1)
        #expect(AudioHardening.answer(bad) == .stays(reason: "exit 1, Error: invalid hardening mode: bogus"))
        let late = GuestShellOutput(text: appliedText, exitCode: 1)
        #expect(AudioHardening.answer(late) == .stays(reason: "exit 1, no text"))
    }

    @Test func noAnswerAnEmptyAnswerAndAStreamThatEndedWithoutAStatusAreNotSuccess() {
        #expect(AudioHardening.answer(nil) == .stays(reason: "no answer"))
        #expect(AudioHardening.answer(GuestShellOutput(text: "", exitCode: 0)) == .stays(reason: "exit 0, no text"))
        #expect(AudioHardening.answer(GuestShellOutput(text: appliedText, exitCode: nil)) == .stays(reason: "exit none, no text"))
    }

    @Test func aLongReasonIsCutAndStaysOnOneLine() {
        let long = String(repeating: "x", count: 500)
        guard case let .stays(reason) = AudioHardening.answer(GuestShellOutput(text: "\(long)\nsecond\n", exitCode: 2)) else {
            Issue.record("not a refusal")
            return
        }
        #expect(reason == "exit 2, \(String(repeating: "x", count: 160))")
    }
}

struct AudioHardeningBootTests {
    @Test func aBootThatCompletesIssuesTheCommandOnceAndStopsAtTheFirstSuccess() async {
        let rig = Rig([.answer(applied)])
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 1 })
        // Whatever else reports this boot's completion, and a slow second look, sends nothing.
        rig.boot()
        rig.boot()
        try? await Task.sleep(for: .milliseconds(50))
        #expect(rig.shell.commands == [AudioHardening.disableCommand])
        #expect(rig.shell.limits == [AudioHardeningOff.commandLimit])
        #expect(rig.time.waits.isEmpty)
        #expect(rig.console.lines == ["Andarium: the guest's audio hardening is off, 0.0 s after boot completion"])
    }

    @Test func nothingIsSentBeforeTheBootCompletes() async {
        let rig = Rig([.answer(applied)])
        try? await Task.sleep(for: .milliseconds(30))
        #expect(rig.shell.count == 0 && rig.hardening.phase == .waiting && rig.hardening.boots == 0)
        rig.hardening.guestRestarting()
        #expect(rig.shell.count == 0 && rig.hardening.phase == .waiting)
    }

    @Test func aShellThatIsNotUpYetIsAskedAgainEveryTwoSecondsUntilItAnswers() async {
        let rig = Rig([.unreachable, .unreachable, .answer(GuestShellOutput(text: "", exitCode: 127)), .answer(applied)])
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 1 })
        #expect(rig.shell.count == 4, "no command after the first success")
        #expect(rig.time.waits == [.seconds(2), .seconds(2), .seconds(2)])
        #expect(rig.console.lines == ["Andarium: the guest's audio hardening is off, 6.0 s after boot completion (attempt 4)"])
    }

    @Test func aRefusedCommandIsAskedAgainAndTheFirstAnswerThatSucceedsEndsIt() async {
        let rig = Rig([.answer(refused), .answer(applied)])
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 1 })
        #expect(rig.shell.count == 2)
        #expect(rig.console.lines.count == 1 && rig.console.lines[0].contains("(attempt 2)"), "\(rig.console.lines)")
    }

    @Test func aBootTheGuestNeverTookGivesUpAtTheBoundAndSaysWhatTheGuestAnswered() async {
        let rig = Rig([.answer(refused)])
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .gaveUp && rig.console.lines.count == 1 })
        // Every 2 s for the first minute (30 attempts: at 0, 2 ... 58 s), then every 10 s (at 60, 70 ... 600 s).
        let waits = rig.time.waits
        #expect(waits.prefix(30).allSatisfy { $0 == .seconds(2) } && waits.dropFirst(30).allSatisfy { $0 == .seconds(10) })
        #expect(waits.count == 84 && rig.shell.count == 85, "\(waits.count) waits, \(rig.shell.count) commands")
        #expect(rig.time.now == AudioHardeningOff.bound)
        #expect(rig.console.lines.count == 1)
        let line = rig.console.lines.first ?? ""
        #expect(line.hasPrefix("Andarium: the guest's audio hardening stays on after 85 attempts in 600.0 s: exit 255, "), "\(line)")
        #expect(line.contains("Exception occurred while executing 'set-hardening':"), "the guest's own answer: \(line)")
        // No more attempts in this boot.
        try? await Task.sleep(for: .milliseconds(50))
        #expect(rig.shell.count == 85)
    }

    @Test func aGuestThatNeverAnswersIsReportedAsNoAnswer() async {
        let rig = Rig([.unreachable])
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .gaveUp && !rig.console.lines.isEmpty })
        #expect(rig.console.lines.last?.hasSuffix(": no answer") == true, "\(rig.console.lines)")
    }

    @Test func aBootThatSucceededIsTriedAgainAtTheNextBootOfTheRun() async {
        let rig = Rig([.answer(applied)])
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 1 })
        // The guest restarts in place: Android's memory is new, and so is the override's state.
        rig.hardening.guestRestarting()
        #expect(rig.hardening.phase == .waiting)
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .off && rig.shell.count == 2 && rig.console.lines.count == 2 })
        #expect(rig.hardening.boots == 2)
        #expect(rig.console.lines.count == 2)
        // A restart in the middle of the run does not make the same boot ask twice.
        rig.boot()
        try? await Task.sleep(for: .milliseconds(30))
        #expect(rig.shell.count == 2)
    }

    @Test func aBootThatGaveUpIsTriedAgainAtTheNextBoot() async {
        let rig = Rig([.answer(refused)])
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .gaveUp })
        let first = rig.shell.count
        rig.hardening.guestRestarting()
        rig.boot()
        #expect(await eventually { rig.shell.count > first })
        #expect(rig.hardening.boots == 2)
    }

    @Test func aRestartCutsOffTheCommandInFlightAndItsLateAnswerIsNotTheNewBoots() async {
        let rig = Rig([.answer(refused), .parked, .answer(applied)])
        rig.boot()
        #expect(await eventually { rig.shell.parkedCount == 1 })
        rig.hardening.guestRestarting()
        #expect(rig.hardening.phase == .waiting)
        #expect(rig.console.lines.count == 1 && rig.console.lines[0].contains("the boot ended after 1 attempt: exit 255, "),
                "a boot whose guest had refused says so: \(rig.console.lines)")
        // The old boot's command answers after the restart began: it is nothing of the next boot's.
        rig.shell.release(.success(applied))
        try? await Task.sleep(for: .milliseconds(50))
        #expect(rig.hardening.phase == .waiting && rig.console.lines.count == 1 && rig.shell.count == 2)
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 2 })
        #expect(rig.shell.count == 3 && rig.hardening.boots == 2)
    }

    @Test func aCommandThatEndsWithTheRunsCancellationLeavesNoLine() async {
        let rig = Rig([.parked, .answer(applied)])
        rig.boot()
        #expect(await eventually { rig.shell.parkedCount == 1 })
        rig.hardening.runEnded()
        rig.shell.release(.failure(CancellationError()))
        try? await Task.sleep(for: .milliseconds(50))
        #expect(rig.hardening.phase == .stopped && rig.console.lines.isEmpty && rig.shell.count == 1)
    }

    @Test func theRunEndingStopsEveryBootForGood() async {
        // The guest refused once; the second command is in flight when the run ends.
        let rig = Rig([.answer(refused), .parked, .answer(applied)])
        rig.boot()
        #expect(await eventually { rig.shell.parkedCount == 1 })
        rig.hardening.runEnded()
        #expect(rig.hardening.phase == .stopped)
        #expect(rig.console.lines.count == 1 && rig.console.lines[0].contains("the boot ended after 1 attempt: exit 255, "),
                "\(rig.console.lines)")
        // An answer that arrives after the end changes nothing, and nothing is asked again, for this boot or the next.
        rig.shell.release(.success(applied))
        try? await Task.sleep(for: .milliseconds(50))
        #expect(rig.shell.count == 2 && rig.hardening.phase == .stopped && rig.console.lines.count == 1)
        rig.boot()
        rig.hardening.guestRestarting()
        rig.boot()
        try? await Task.sleep(for: .milliseconds(30))
        #expect(rig.shell.count == 2 && rig.hardening.phase == .stopped && rig.hardening.boots == 1)
    }

    @Test func aBootCutOffBeforeTheGuestAnsweredAnythingSaysNothing() async {
        let rig = Rig([.parked])
        rig.boot()
        #expect(await eventually { rig.shell.parkedCount == 1 })
        rig.hardening.guestRestarting()
        rig.shell.release(.failure(CancellationError()))
        try? await Task.sleep(for: .milliseconds(30))
        #expect(rig.console.lines.isEmpty)
    }

    // MARK: A guest the host holds still

    @Test func aPauseDuringTheConnectCutsTheCommandOffAndTheResumeSendsItAgainOnce() async {
        // The first command waits as a connect does on a guest that stands still: for ever, until it is cancelled.
        let rig = Rig([.hangs, .answer(applied)])
        rig.boot()
        #expect(await eventually { rig.shell.hangingCount == 1 })
        rig.pause()
        #expect(await eventually { rig.shell.cancelled == 1 }, "the command in flight is cancelled at the pause")
        // While the guest stands still nothing goes out, and the boot's work is not over.
        try? await Task.sleep(for: .milliseconds(40))
        #expect(rig.shell.count == 1 && rig.hardening.phase == .running && rig.console.lines.isEmpty)
        rig.resume()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 1 })
        #expect(rig.shell.count == 2, "the command lands once after the resume")
        // The command that was cut off was no answer: the line does not call the second an attempt.
        #expect(rig.console.lines == ["Andarium: the guest's audio hardening is off, 0.0 s after boot completion"])
        // Nothing more is sent, and a second pause and resume of a boot that succeeded send nothing.
        rig.pause()
        rig.resume()
        try? await Task.sleep(for: .milliseconds(40))
        #expect(rig.shell.count == 2 && rig.hardening.phase == .off && rig.console.lines.count == 1)
    }

    @Test func aPauseBetweenTwoAttemptsEndsTheWaitAndTheResumeAsksAtOnceWithTheCountKept() async {
        let rig = Rig([.answer(refused), .answer(applied)], parkWaits: true)
        rig.boot()
        #expect(await eventually { rig.time.parkedWaits == 1 })
        #expect(rig.shell.count == 1)
        rig.pause()
        #expect(await eventually { rig.time.cancelledWaits == 1 }, "the wait between the attempts is cancelled")
        try? await Task.sleep(for: .milliseconds(40))
        #expect(rig.shell.count == 1 && rig.hardening.phase == .running)
        rig.resume()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 1 })
        #expect(rig.shell.count == 2)
        // The refusal before the pause was an answer: this is the second attempt, with no running time lost to the wait.
        #expect(rig.console.lines == ["Andarium: the guest's audio hardening is off, 0.0 s after boot completion (attempt 2)"])
    }

    @Test func aBootThatCompletesWhileTheGuestIsHeldSendsNothingUntilTheResume() async {
        let rig = Rig([.answer(applied)], startsPaused: true)
        rig.boot()
        try? await Task.sleep(for: .milliseconds(40))
        #expect(rig.shell.count == 0 && rig.hardening.phase == .running && rig.hardening.boots == 1)
        // A second report of the same boot starts nothing either.
        rig.boot()
        try? await Task.sleep(for: .milliseconds(20))
        #expect(rig.shell.count == 0)
        rig.resume()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 1 })
        #expect(rig.shell.count == 1)
    }

    @Test func aPauseAndAResumeChangeNothingWhereNoWorkWaits() async {
        let rig = Rig([.answer(applied)])
        rig.pause()
        rig.resume()
        #expect(rig.shell.count == 0 && rig.hardening.phase == .waiting && rig.hardening.boots == 0)
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 1 })
        rig.pause()
        rig.resume()
        try? await Task.sleep(for: .milliseconds(40))
        #expect(rig.shell.count == 1 && rig.hardening.phase == .off && rig.console.lines.count == 1)
    }

    @Test func theLateAnswerOfACommandThePauseCutOffIsNotTheStretchesAfterIt() async {
        let rig = Rig([.parked, .answer(applied)])
        rig.boot()
        #expect(await eventually { rig.shell.parkedCount == 1 })
        rig.pause()
        rig.resume()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 1 })
        // The cut-off command answers after all, with a refusal: it is nobody's.
        rig.shell.release(.success(refused))
        try? await Task.sleep(for: .milliseconds(50))
        #expect(rig.hardening.phase == .off && rig.console.lines.count == 1 && rig.shell.count == 2)
    }

    @Test func aRestartOfAHeldBootSendsNothingAtTheResumeAndTheNextBootAsksOnce() async {
        let rig = Rig([.hangs, .answer(applied)])
        rig.boot()
        #expect(await eventually { rig.shell.hangingCount == 1 })
        rig.pause()
        rig.hardening.guestRestarting()
        #expect(rig.hardening.phase == .waiting)
        rig.resume()
        try? await Task.sleep(for: .milliseconds(40))
        #expect(rig.shell.count == 1, "the resume of a boot that is gone sends nothing")
        rig.boot()
        #expect(await eventually { rig.hardening.phase == .off && rig.console.lines.count == 1 })
        #expect(rig.shell.count == 2 && rig.hardening.boots == 2)
    }

    @Test func theRunEndingWhileTheGuestIsHeldSendsNothingAtTheResume() async {
        let rig = Rig([.hangs, .answer(applied)])
        rig.boot()
        #expect(await eventually { rig.shell.hangingCount == 1 })
        rig.pause()
        rig.hardening.runEnded()
        rig.resume()
        try? await Task.sleep(for: .milliseconds(40))
        #expect(rig.shell.count == 1 && rig.hardening.phase == .stopped && rig.console.lines.isEmpty)
    }
}
