// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Observation

/// Android's media volume as `cmd media_session volume --stream 3 --get` reports it.
public struct VolumeLevel: Equatable, Sendable {
    public var level: Int
    public var maximum: Int

    public init(level: Int, maximum: Int) {
        self.level = level
        self.maximum = maximum
    }

    /// The level as a share of the maximum, which is how iOS's own volume controls say it.
    public var percent: Int? {
        maximum > 0 ? Int((Double(level) / Double(maximum) * 100).rounded()) : nil
    }

    /// The level as a fraction of the maximum, for a percent in the person's language.
    public var fraction: Double? {
        maximum > 0 ? Double(level) / Double(maximum) : nil
    }

    /// STREAM_MUSIC, which Android's volume keys change while no call rings or runs.
    public static let readCommand = "cmd media_session volume --stream 3 --get"

    /// One step of the stream. Android 17's `cmd media_session volume --adj` and `--set` are
    /// refused by their own AppOps package check from the shell; the audio service's command
    /// steps the stream.
    public static func stepCommand(up: Bool) -> String {
        "cmd audio adj-volume 3 \(up ? "RAISE" : "LOWER")"
    }

    /// Reads "volume is 7 in range [0..15]".
    public static func parse(_ text: String) -> VolumeLevel? {
        guard let match = text.firstMatch(of: /volume is (\d+) in range \[\d+\.\.(\d+)\]/),
            let level = Int(match.1), let maximum = Int(match.2)
        else { return nil }
        return VolumeLevel(level: level, maximum: maximum)
    }

    /// One step as Android would take it: up to the maximum, down to zero.
    public func stepped(up: Bool) -> VolumeLevel {
        VolumeLevel(level: min(maximum, max(0, level + (up ? 1 : -1))), maximum: maximum)
    }
}

/// A slide on the Volume key, for a person who does not use VoiceOver: the first step comes at
/// a short flick, and one more for each further `stride` points, up for louder and down for
/// softer. The steps are counted from where the touch began, so that sliding back takes them
/// back, as a slider does. The count belongs to the touch: a touch that is cut off (the phone
/// locks, a call comes in) never ends, and the touch after it starts from nothing.
public struct KeyBarSlide: Equatable, Sendable {
    /// The travel that makes the first step.
    public static let first: CGFloat = 8
    /// The travel of each step after it.
    public static let stride: CGFloat = 16

    private var taken = 0
    private var touch: CGPoint?

    public init() {}

    /// The steps to take now (positive louder, negative softer) for a touch that began at
    /// `start` and has moved `up` points since (negative: down).
    public mutating func steps(for up: CGFloat, from start: CGPoint) -> Int {
        if touch != start {
            touch = start
            taken = 0
        }
        let travel = abs(up)
        let counted = travel < Self.first ? 0 : 1 + Int((travel - Self.first) / Self.stride)
        let total = up < 0 ? -counted : counted
        defer { taken = total }
        return total - taken
    }
}

/// The key bar's Volume key: one adjustable element whose value is Android's media volume.
///
/// Every step and every read goes through one queue, one command at a time, so that a read
/// never lands between a step and its read-back and no step is lost to a quick swipe: the
/// steps that come in while a command runs go out together in the next, in order, each its
/// own `adj-volume`, followed by one read. A swipe shows its step at once (`shown`), and the
/// read that follows settles it: if Android's level differs from what was shown, the read's
/// is shown and reported (`Event.changed`). A swipe made before any level is confirmed shows
/// nothing until Android confirms it, and the level it comes to is reported once, when the
/// swipes made meanwhile have been carried out.
///
/// When the guest does not answer (the shell throws, the read cannot be understood, or the
/// command is still out at `deadline`, whether or not the shell ever returns), the steps that
/// were out are unknown, so `shown` goes back to the last level that was confirmed (none if
/// there was none), the steps still waiting behind them are dropped (a volume that jumps later
/// would surprise more than one that did not move), and, if steps were out or waiting,
/// `Event.unanswered` is reported once, however many swipes it took: a swipe is never lost
/// without a word. A failed read that no swipe went with is silent.
///
/// A step that was sent may still be carried out late, whatever the host heard of it, so the
/// level is not known until a read comes through. A read follows the unanswered command, as
/// soon as it is over (for a command that is still out at the deadline, when it returns, however
/// late): the level it finds is shown and reported (`Event.changed`) if it is not the one
/// shown, so a step that came to pass after the sentence that said it did not is said as the
/// level it made. A guest that is still not answering is asked again after a pause (`readPause`),
/// up to `readRetries` times, about a minute in all with the reads' own limits; a read that is
/// understood, a swipe, a read that VoiceOver's landing asks for, and the end of the run stop the
/// pauses, and after the last nothing asks again until the next swipe or read. While the level is
/// not known a swipe is not added to the last level confirmed, which may be stale: it is sent, and
/// the level it comes to is reported when known.
/// Swipes made after the deadline are kept: they wait in a fresh queue for the command that
/// expired to be over, so that two commands are never out at once, and what the expired one
/// brings is not taken for the level, the read after it is.
@MainActor @Observable
public final class KeyBarVolume {
    /// Runs one command in the guest's shell and returns its output. It returns or throws by
    /// its own limit; a run that outlasts `deadline` is given up on.
    public typealias Shell = @Sendable (_ command: String, _ limit: Duration) async throws -> String
    /// Waits for a span of time: the channel's deadline is one. The continuous clock's, or a test's own.
    public typealias Sleep = @Sendable (_ span: Duration) async throws -> Void

    public enum Event: Equatable, Sendable {
        /// A read found Android's level other than the one shown, or confirmed the level of a
        /// swipe made before any level was confirmed.
        case changed(VolumeLevel)
        /// The guest did not answer a swipe: one that was sent, or one that waited behind a
        /// command that failed.
        case unanswered
    }

    /// How long a command may take, in the guest's running time.
    public static let limit = Duration.seconds(3)
    /// How long the channel waits for the shell before it gives up on a command.
    public static let deadline = Duration.seconds(5)
    /// How long the channel waits before it asks again for the level that an unanswered step left unknown.
    public static let readPause = Duration.seconds(3)
    /// How many times it asks again, after the read that follows the unanswered step.
    public static let readRetries = 10

    /// The level the key shows: the last one confirmed with the swipes not yet confirmed
    /// applied; nil until Android has been read.
    public private(set) var shown: VolumeLevel?
    /// The last command was not answered. It stays until a read comes through.
    public private(set) var isUnanswered = false

    @ObservationIgnored public var report: @MainActor (Event) -> Void = { _ in }
    @ObservationIgnored private let shell: Shell
    @ObservationIgnored private let deadline: Duration
    @ObservationIgnored private let sleep: Sleep
    @ObservationIgnored private var confirmed: VolumeLevel?
    /// A swipe was made while the level was not known, and its level is not yet.
    @ObservationIgnored private var swipedBlind = false
    /// Steps were sent or waiting and Android did not answer: they may have been carried out, or may
    /// yet be, so `confirmed` may be stale. A read that is understood ends it.
    @ObservationIgnored private var stepsUnknown = false
    @ObservationIgnored private var inFlight: [Bool] = []
    @ObservationIgnored private var queued: [Bool] = []
    @ObservationIgnored private var wantsRead = false
    /// The pause before the next read of an unknown level, and how many such pauses are left.
    @ObservationIgnored private var pausedRead: Task<Void, Never>?
    @ObservationIgnored private var retriesLeft = 0
    @ObservationIgnored private var worker: Task<Void, Never>?
    @ObservationIgnored private var ended = false
    /// The command out now, and the one that expired and has not yet returned.
    @ObservationIgnored private var race: Race<Answer>?
    @ObservationIgnored private var expired: Task<String?, Never>?

    public init(
        deadline: Duration = KeyBarVolume.deadline,
        sleep: @escaping Sleep = { try await Task.sleep(for: $0) },
        shell: @escaping Shell
    ) {
        self.deadline = deadline
        self.sleep = sleep
        self.shell = shell
    }

    /// A swipe up (louder) or down (softer).
    public func step(up: Bool) {
        guard !ended else { return }
        // The swipe's command carries a read of its own.
        stopPausedRead()
        if confirmed == nil || stepsUnknown { swipedBlind = true }
        queued.append(up)
        shown = projected()
        run()
    }

    /// Reads Android's level: as the key appears, and as VoiceOver comes to it, since Android's
    /// own volume can change meanwhile.
    public func refresh() {
        guard !ended else { return }
        stopPausedRead()
        wantsRead = true
        run()
    }

    /// The run is over: nothing more is sent.
    public func end() {
        ended = true
        stopPausedRead()
        worker?.cancel()
        worker = nil
        race?.resume(.expired)
        queued = []
        inFlight = []
        wantsRead = false
        swipedBlind = false
        stepsUnknown = false
    }

    private func projected() -> VolumeLevel? {
        guard var level = confirmed else { return nil }
        // The level a swipe would add to is not known: the key keeps what it shows until Android says.
        if stepsUnknown { return level }
        for up in inFlight + queued { level = level.stepped(up: up) }
        return level
    }

    private func stopPausedRead() {
        pausedRead?.cancel()
        pausedRead = nil
    }

    /// Asks for the level once more after `readPause`, if the run goes on, the level is still unknown, and
    /// the tries are not used up. Nothing is waiting for the pause once it is over.
    private func askAgainAfterAPause() {
        guard !ended, stepsUnknown, retriesLeft > 0, pausedRead == nil else { return }
        retriesLeft -= 1
        let sleep = sleep
        pausedRead = Task { [weak self] in
            do { try await sleep(Self.readPause) } catch { return }
            guard let self, !ended, stepsUnknown else { return }
            pausedRead = nil
            wantsRead = true
            run()
        }
    }

    private func run() {
        guard worker == nil else { return }
        worker = Task { await drain() }
    }

    private func drain() async {
        while true {
            // The command that expired may still be out: the next one waits for it to be over.
            if let stale = expired {
                _ = await stale.value
                expired = nil
            }
            guard !ended, !queued.isEmpty || wantsRead else { break }
            let steps = queued
            inFlight = steps
            queued = []
            wantsRead = false
            let command = (steps.map(VolumeLevel.stepCommand(up:)) + [VolumeLevel.readCommand]).joined(
                separator: "; ")
            let (answer, call) = await send(command)
            guard !ended else { break }
            inFlight = []
            if case .text(let text?) = answer, let level = VolumeLevel.parse(text) {
                let before = shown
                confirmed = level
                isUnanswered = false
                stepsUnknown = false
                stopPausedRead()
                shown = projected()
                // A read says a level that is not the one shown; the level that swipes made
                // before any was confirmed come to is said too, once they are all carried out.
                if queued.isEmpty {
                    if swipedBlind || before.map({ $0 != level }) == true { report(.changed(level)) }
                    swipedBlind = false
                }
            } else {
                // Nothing that comes of an expired command counts, and the next waits for it.
                if case .expired = answer { expired = call }
                let dropped = !queued.isEmpty
                queued = []
                shown = confirmed
                isUnanswered = true
                swipedBlind = false
                if !steps.isEmpty || dropped {
                    stepsUnknown = true
                    report(.unanswered)
                    // A read, once the command that was out is over: what Android did with the steps
                    // after all is said when it differs from what the key shows.
                    wantsRead = true
                    retriesLeft = Self.readRetries
                } else if stepsUnknown {
                    // That read did not come through either: it is asked again after a pause.
                    askAgainAfterAPause()
                }
            }
        }
        worker = nil
    }

    /// What one command came to: the shell's text (nil if it threw), or its deadline.
    private enum Answer: Sendable {
        case text(String?)
        case expired
    }

    /// Runs `command` in a task of its own and waits for it or for the deadline, whichever
    /// comes first, without joining the shell: a shell whose connection does not return (one
    /// that waits on an attempt to connect) cannot hold the deadline. The command's task is
    /// handed back, to be waited for before the next command goes out.
    private func send(_ command: String) async -> (Answer, Task<String?, Never>) {
        let shell = shell
        let deadline = deadline
        let sleep = sleep
        let call = Task.detached { try? await shell(command, Self.limit) }
        let answer = await withCheckedContinuation { (continuation: CheckedContinuation<Answer, Never>) in
            let race = Race(continuation)
            self.race = race
            let watcher = Task.detached {
                do { try await sleep(deadline) } catch { return }
                race.resume(.expired)
            }
            Task.detached {
                let text = await call.value
                watcher.cancel()
                race.resume(.text(text))
            }
        }
        race = nil
        if case .expired = answer { call.cancel() }
        return (answer, call)
    }
}

/// Resumes a continuation once, from whichever of the tasks that race for it gets there first.
private final class Race<Value: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var continuation: CheckedContinuation<Value, Never>?

    init(_ continuation: CheckedContinuation<Value, Never>) { self.continuation = continuation }

    func resume(_ value: Value) {
        lock.lock()
        let held = continuation
        continuation = nil
        lock.unlock()
        held?.resume(returning: value)
    }
}
