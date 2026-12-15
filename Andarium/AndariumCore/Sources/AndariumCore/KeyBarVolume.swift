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

/// The key bar's Volume key: one adjustable element whose value is Android's media volume.
///
/// Every step and every read goes through one queue, one command at a time, so that a read
/// never lands between a step and its read-back and no step is lost to a quick swipe: the
/// steps that come in while a command runs go out together in the next, in order, each its
/// own `adj-volume`, followed by one read. A swipe shows its step at once (`shown`), and the
/// read that follows settles it: if Android's level differs from what was shown, the read's
/// is shown and reported (`Event.changed`).
///
/// When the guest does not answer (the shell throws, the read cannot be understood, or the
/// command takes longer than `deadline`), the steps that were out are unknown, so `shown` goes
/// back to the last level that was confirmed (none if there was none), the steps still
/// waiting behind them are dropped (a volume that jumps later would surprise more than one that
/// did not move), and `Event.unanswered` is reported once. The next swipe or read tries again.
@MainActor @Observable
public final class KeyBarVolume {
    /// Runs one command in the guest's shell and returns its output. It returns or throws by
    /// its own limit; a run that outlasts `deadline` is given up on.
    public typealias Shell = @Sendable (_ command: String, _ limit: Duration) async throws -> String

    public enum Event: Equatable, Sendable {
        /// A read found Android's level other than the one shown.
        case changed(VolumeLevel)
        /// The guest did not answer.
        case unanswered
    }

    /// How long a command may take, in the guest's running time.
    public static let limit = Duration.seconds(3)
    /// How long the channel waits for the shell before it gives up on a command.
    public static let deadline = Duration.seconds(5)

    /// The level the key shows: the last one confirmed with the swipes not yet confirmed
    /// applied; nil until Android has been read.
    public private(set) var shown: VolumeLevel?
    /// The last command was not answered. It stays until a read comes through.
    public private(set) var isUnanswered = false

    @ObservationIgnored public var report: @MainActor (Event) -> Void = { _ in }
    @ObservationIgnored private let shell: Shell
    @ObservationIgnored private var confirmed: VolumeLevel?
    @ObservationIgnored private var inFlight: [Bool] = []
    @ObservationIgnored private var queued: [Bool] = []
    @ObservationIgnored private var wantsRead = false
    @ObservationIgnored private var worker: Task<Void, Never>?
    @ObservationIgnored private var ended = false

    public init(shell: @escaping Shell) {
        self.shell = shell
    }

    /// A swipe up (louder) or down (softer).
    public func step(up: Bool) {
        guard !ended else { return }
        queued.append(up)
        shown = projected()
        run()
    }

    /// Reads Android's level: as the key appears, and as VoiceOver comes to it, since Android's
    /// own volume can change meanwhile.
    public func refresh() {
        guard !ended else { return }
        wantsRead = true
        run()
    }

    /// The run is over: nothing more is sent.
    public func end() {
        ended = true
        worker?.cancel()
        worker = nil
        queued = []
        inFlight = []
        wantsRead = false
    }

    private func projected() -> VolumeLevel? {
        guard var level = confirmed else { return nil }
        for up in inFlight + queued { level = level.stepped(up: up) }
        return level
    }

    private func run() {
        guard worker == nil else { return }
        worker = Task { await drain() }
    }

    private func drain() async {
        while !ended, !queued.isEmpty || wantsRead {
            inFlight = queued
            queued = []
            wantsRead = false
            let command = (inFlight.map(VolumeLevel.stepCommand(up:)) + [VolumeLevel.readCommand]).joined(
                separator: "; ")
            let answer = await send(command)
            guard !ended else { break }
            inFlight = []
            if let level = answer {
                let before = shown
                confirmed = level
                isUnanswered = false
                shown = projected()
                if queued.isEmpty, let before, before != level { report(.changed(level)) }
            } else {
                queued = []
                shown = confirmed
                isUnanswered = true
                report(.unanswered)
            }
        }
        worker = nil
    }

    private func send(_ command: String) async -> VolumeLevel? {
        let shell = shell
        do {
            let text = try await withThrowingTaskGroup(of: String.self) { group in
                group.addTask { try await shell(command, Self.limit) }
                group.addTask {
                    try await Task.sleep(for: Self.deadline)
                    throw CancellationError()
                }
                defer { group.cancelAll() }
                return try await group.next() ?? ""
            }
            return VolumeLevel.parse(text)
        } catch {
            return nil
        }
    }
}
