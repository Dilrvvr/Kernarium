// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Android 17's playback hardening mutes an app's player a few seconds after
/// the app leaves the front, unless one of the app's foreground services may
/// control audio. Android refuses such a service to an app it started in the
/// background at boot, and the guest's apps are all out of front whenever the
/// application keeps the guest running behind the screen (the Keep media
/// playing mode turns Android's screen off): such a player goes silent. The
/// application turns the hardening off for all guest apps with the shell's own
/// command (the shell holds the permission it needs), once at each Android
/// boot: the override lives in Android's memory, so a restart loses it. The
/// enforcement level is fixed when a track is made, so the command goes out as
/// soon as the shell answers.
public enum AudioHardening {
    /// Run in the guest's shell.
    public static let disableCommand = "cmd audio set-hardening disable"

    /// The line the command prints as it calls Android.
    static let appliedLine = "calling AudioManager.setHardeningOverride(HARDENING_DISABLE)"

    /// How one command came out.
    public enum Answer: Equatable, Sendable {
        /// Android's hardening is off for the boot.
        case off
        /// It is on. `reason` says what the guest answered, on one line.
        case stays(reason: String)
    }

    /// What the shell printed on both streams: the command framework prints a thrown exception on stderr, and
    /// `ShellResult.text` is stdout alone.
    public static func output(of result: ShellResult) -> GuestShellOutput {
        var text = result.text
        let errors = String(decoding: result.stderr, as: UTF8.self)
        if !errors.isEmpty, !text.isEmpty, !text.hasSuffix("\n") { text += "\n" }
        return GuestShellOutput(text: text + errors, exitCode: result.exitCode)
    }

    /// The reading of the command's answer: success is the line the command prints as it calls Android on a line of
    /// its own, an exit status of zero and no exception on either stream. A refusal prints its exception and exits
    /// non-zero, a bad word prints `Error:` and exits non-zero, and no output at all is no answer.
    public static func answer(_ output: GuestShellOutput?) -> Answer {
        guard let output else { return .stays(reason: "no answer") }
        let lines = output.text.split(whereSeparator: \.isNewline)
            .map { $0.trimmingCharacters(in: .whitespaces) }
            .filter { !$0.isEmpty }
        if output.exitCode == 0, lines.contains(appliedLine), !output.text.contains("Exception") { return .off }
        let said = lines.filter { $0 != appliedLine }.joined(separator: " | ")
        let code = output.exitCode.map(String.init) ?? "none"
        return .stays(reason: "exit \(code), \(said.isEmpty ? "no text" : String(said.prefix(160)))")
    }
}

/// Turns the guest's audio hardening off once in each Android boot of a run
/// (`AudioHardening`). The first report of a boot's completion begins the work:
/// the command goes out at once and, while it fails or is not answered (the
/// shell is not up yet, or the guest refused it), again every `quickRetry` for
/// the first `quickWindow` and every `slowRetry` after it, until one succeeds
/// or `bound` of the guest's running time has passed since the boot completed.
/// One success ends the boot's work, whatever else reports its completion.
///
/// A guest the host holds still (`guestPaused`) answers nothing, and its connect
/// waits on running time that does not pass: the attempt in flight is cut off and
/// the boot's work waits, with what it has counted, for `guestResumed`, which
/// sends again at once. A guest that restarts inside the run asks again at its
/// next boot, whether this one succeeded, gave up or was cut off.
public final class AudioHardeningOff: @unchecked Sendable {
    public enum Phase: Equatable, Sendable {
        /// The boot under way has not completed yet, or was cut off.
        case waiting
        /// The command is being tried, or waits for the guest to run again.
        case running
        /// The command succeeded in this boot.
        case off
        /// `bound` passed without a success in this boot.
        case gaveUp
        /// The run ended: no more attempts.
        case stopped
    }

    /// The guest's shell for one boot's command, as the caller made it when the boot completed.
    public typealias Shell = @Sendable (String, Duration) async throws -> GuestShellOutput

    /// How long one command may take, in the guest's running time.
    public static let commandLimit = Duration.seconds(10)
    /// The wait between two attempts in the first minute after the boot
    /// completed, and after it.
    public static let quickRetry = Duration.seconds(2)
    public static let quickWindow = Duration.seconds(60)
    public static let slowRetry = Duration.seconds(10)
    /// How long a boot is tried for after it completed, in the guest's running
    /// time.
    public static let bound = Duration.seconds(600)

    private let now: @Sendable () -> Duration
    private let isPaused: @Sendable () -> Bool
    private let sleep: @Sendable (Duration) async throws -> Void
    private let report: @Sendable (String) -> Void

    private let lock = NSLock()
    private var current = Phase.waiting
    private var task: Task<Void, Never>?
    /// Tells the attempts of a boot, or of a stretch of it between two pauses, from those of the one that replaced
    /// them.
    private var generation = 0
    private var started = 0
    /// The boot under way: its shell, when it completed on the guest's running clock, and whether its work waits
    /// for the guest to run again.
    private var shell: Shell?
    private var began = Duration.zero
    private var held = false
    /// What the boot under way has had answered so far: the attempts and what the guest last said, for the line a
    /// cut-off boot leaves.
    private var attemptsMade = 0
    private var lastReason: String?

    /// `now` is the guest's running clock (`GuestRunClock`) and `isPaused` says whether it stands still; `sleep`
    /// waits between two attempts and `report` is the console.
    public init(
        now: @escaping @Sendable () -> Duration,
        isPaused: @escaping @Sendable () -> Bool = { false },
        sleep: @escaping @Sendable (Duration) async throws -> Void = { try await Task.sleep(for: $0) },
        report: @escaping @Sendable (String) -> Void = { print($0) }
    ) {
        self.now = now
        self.isPaused = isPaused
        self.sleep = sleep
        self.report = report
    }

    public var phase: Phase { lock.withLock { current } }

    /// How many boots have begun their attempts in this run.
    public var boots: Int { lock.withLock { started } }

    /// Android reported its boot done; `shell` is the guest's shell for this boot's command. The first report of a
    /// boot begins the attempts (they wait for the resume when the guest is held); a later one, while they run
    /// or after they ended, does nothing.
    public func guestBooted(shell: @escaping Shell) {
        lock.withLock {
            guard current == .waiting else { return }
            current = .running
            started += 1
            generation += 1
            attemptsMade = 0
            lastReason = nil
            self.shell = shell
            began = now()
            held = isPaused()
            if !held { startAttempts() }
        }
    }

    /// The host holds the guest still: the command in flight and the wait between two attempts end, and the boot's
    /// work waits for `guestResumed`.
    public func guestPaused() {
        lock.withLock {
            guard current == .running, !held else { return }
            held = true
            task?.cancel()
            task = nil
            generation += 1
        }
    }

    /// The guest runs again: a boot whose work waited sends again at once.
    public func guestResumed() {
        lock.withLock {
            guard current == .running, held else { return }
            held = false
            generation += 1
            startAttempts()
        }
    }

    /// The guest restarts inside the run: an attempt in flight is cut off, and
    /// the next boot begins its own.
    public func guestRestarting() {
        let line = lock.withLock { () -> String? in
            switch current {
            case .running:
                let line = cutOffLine()
                endBoot()
                current = .waiting
                return line
            case .off, .gaveUp:
                current = .waiting
                return nil
            case .waiting, .stopped:
                return nil
            }
        }
        if let line { report(line) }
    }

    /// The run is over, and so are the attempts.
    public func runEnded() {
        let line = lock.withLock { () -> String? in
            let line = current == .running ? cutOffLine() : nil
            endBoot()
            current = .stopped
            return line
        }
        if let line { report(line) }
    }

    /// The boot's work is over, finished or cut off: the lock is held.
    private func endBoot() {
        task?.cancel()
        task = nil
        generation += 1
        shell = nil
        held = false
    }

    /// What a boot that ended before its attempts did says, if the guest had
    /// answered: the lock is held.
    private func cutOffLine() -> String? {
        guard let lastReason else { return nil }
        return "Andarium: the guest's audio hardening stays on, the boot ended after \(Self.tries(attemptsMade)): \(lastReason)"
    }

    /// The lock is held.
    private func startAttempts() {
        let mine = generation
        task = Task.detached(priority: .userInitiated) { [self] in await attempts(generation: mine) }
    }

    private func attempts(generation mine: Int) async {
        while true {
            if Task.isCancelled { return }
            guard let (shell, began) = lock.withLock({ () -> (Shell, Duration)? in
                guard generation == mine, current == .running, let shell else { return nil }
                return (shell, self.began)
            }) else { return }
            let output: GuestShellOutput?
            do {
                output = try await shell(AudioHardening.disableCommand, Self.commandLimit)
            } catch {
                if Task.isCancelled { return }
                output = nil
            }
            if Task.isCancelled { return }
            let elapsed = now() - began
            let answer = AudioHardening.answer(output)
            // The answer counts for the stretch that asked: one that came after a pause or a restart is not this one's.
            guard let count = lock.withLock({ () -> Int? in
                guard generation == mine, current == .running else { return nil }
                attemptsMade += 1
                if case let .stays(reason) = answer { lastReason = reason }
                return attemptsMade
            }) else { return }
            switch answer {
            case .off:
                finish(generation: mine, phase: .off, attempts: count, after: elapsed, reason: nil)
                return
            case let .stays(reason):
                if elapsed >= Self.bound {
                    finish(generation: mine, phase: .gaveUp, attempts: count, after: elapsed, reason: reason)
                    return
                }
            }
            do {
                try await sleep(elapsed < Self.quickWindow ? Self.quickRetry : Self.slowRetry)
            } catch {
                return
            }
        }
    }

    private func finish(generation mine: Int, phase: Phase, attempts: Int, after: Duration, reason: String?) {
        let standing = lock.withLock { () -> Bool in
            guard generation == mine, current == .running else { return false }
            current = phase
            task = nil
            shell = nil
            return true
        }
        guard standing else { return }
        let seconds = Self.seconds(after)
        if let reason {
            report("Andarium: the guest's audio hardening stays on after \(Self.tries(attempts)) in \(seconds) s: \(reason)")
        } else {
            report("Andarium: the guest's audio hardening is off, \(seconds) s after boot completion"
                + (attempts > 1 ? " (attempt \(attempts))" : ""))
        }
    }

    private static func tries(_ count: Int) -> String {
        count == 1 ? "1 attempt" : "\(count) attempts"
    }

    private static func seconds(_ duration: Duration) -> String {
        let parts = duration.components
        return String(format: "%.1f", Double(parts.seconds) + Double(parts.attoseconds) / 1e18)
    }
}
