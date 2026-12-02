// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a read of Android's media gave.
public struct MediaReading: Equatable, Sendable {
    public enum Outcome: Equatable, Sendable {
        /// The reader saw the media sessions: the one the host follows, or
        /// none.
        case session(MediaSession?)
        /// The reader could not say (a cut or unreadable answer): what the host
        /// knew stays.
        case unreadable
    }

    public var outcome: Outcome
    /// Android's elapsed real time in milliseconds when it was read, nil when
    /// the reader could not tell.
    public var uptimeMs: Int64?

    public init(outcome: Outcome, uptimeMs: Int64? = nil) {
        self.outcome = outcome
        self.uptimeMs = uptimeMs
    }
}

/// What came of a command to Android's session.
public enum MediaSendResult: Equatable, Sendable {
    case sent
    /// The session the command names is not one the reader can reach.
    case noSuchSession
    /// The reader has no way to send this command.
    case notSupported
    case failed
}

/// How the host reads Android's media and sends it commands: the seam between
/// the policy and the guest. Everything it returns came from the guest and is
/// untrusted; the reader bounds it before it builds a `MediaSession`. The
/// media bridge tool's client is the reader of an image that carries the tool;
/// `DumpMediaSource` is the fallback that reads `dumpsys`, which no image
/// offers passthrough with (`MediaPassthrough`) and tests use.
///
/// The channel cancels the task of a call whose run ended before the call
/// returned, and a source checks `Task.checkCancellation()` where it is entered
/// (a call that waits for the source's own queue is entered after the run
/// ended): a cancelled call touches no guest.
public protocol MediaSource: Sendable {
    func read() async throws -> MediaReading
    /// Sends `op` to the session of `package`, which is the one the host last
    /// read and shows.
    func send(_ op: AndroidMediaOp, to package: String) async throws -> MediaSendResult
    /// A source that is told of Android's media (the bridge's stream writes a
    /// frame whenever the session changes) says so through `changed`, and the
    /// channel reads it again then. A source that has to be asked ignores it.
    /// `changed` may be called from any thread, and again after a reset.
    func observe(_ changed: @escaping @Sendable () -> Void)
    /// A guest run began or ended, or the guest restarted: nothing of the last
    /// one carries over, and a stream the source holds ends.
    func reset()
}

extension MediaSource {
    public func observe(_ changed: @escaping @Sendable () -> Void) {}
    public func reset() {}
}

/// Reads `dumpsys media_session` through the guest's shell, and sends the
/// media keys of `cmd media_session dispatch`, which reach Android's media key
/// session and no other. It gives no duration, no artwork and no seeking.
public final class DumpMediaSource: MediaSource, @unchecked Sendable {
    /// Android's clock first, then the dump: `PlaybackState`'s update time is
    /// read from the same clock.
    public static let readCommand = "dumpsys alarm | grep -m1 -o 'nowELAPSED=[0-9]*'; dumpsys media_session"

    public static func dispatchCommand(for op: AndroidMediaOp) -> String? {
        op.dispatchKeyword.map { "cmd media_session dispatch \($0)" }
    }

    private let shell: any GuestShell
    private let readLimit: Duration
    private let lock = NSLock()
    /// The package of the media button session in the last reading: the only
    /// one a dispatch can reach.
    private var reachable: String?

    public init(shell: any GuestShell, readLimit: Duration = .seconds(10)) {
        self.shell = shell
        self.readLimit = readLimit
    }

    public func read() async throws -> MediaReading {
        // The channel cancels the work of a run that ended: a source that is
        // entered after that touches no guest.
        try Task.checkCancellation()
        let output = try await shell.run(Self.readCommand, limit: readLimit)
        let dump = MediaSessionDump.parse(output.text)
        let chosen = dump.chosen
        lock.withLock { reachable = chosen.flatMap { $0.isMediaButton ? $0.session.package : nil } }
        guard dump.isComplete else { return MediaReading(outcome: .unreadable, uptimeMs: dump.elapsedMs) }
        return MediaReading(outcome: .session(chosen?.session), uptimeMs: dump.elapsedMs)
    }

    public func send(_ op: AndroidMediaOp, to package: String) async throws -> MediaSendResult {
        try Task.checkCancellation()
        guard let command = Self.dispatchCommand(for: op) else { return .notSupported }
        guard lock.withLock({ reachable }) == package else { return .noSuchSession }
        let output = try await shell.run(command, limit: readLimit)
        return output.exitCode == 0 ? .sent : .failed
    }
}

/// When the host reads Android's media while its sound plays, as a pure value
/// the channel's driver follows: a read when the output's stream starts or
/// stops, one `interval` after the last while the stream runs, and one a
/// moment after each command it sends. A guest whose sound is silent is never
/// read, so it is never woken for this. At most one read is in flight, and no
/// two asked reads start within `minimumGap`: a trigger that arrives meanwhile
/// makes one more read, with the state of that moment, once the read has
/// returned and the gap has passed. A change the source pushes (the bridge's
/// frame, which costs the guest nothing to read) is read at once, with no gap,
/// the moment no read is in flight. The caller gives the time of each call on
/// one clock.
public struct MediaReadScheduler: Equatable, Sendable {
    /// How often a running stream's media is read, front and behind.
    public static let interval = 10.0
    /// How long after a command Android's session is read: its state settles
    /// (a skip buffers for a while) before it is worth reading.
    public static let commandSettle = 1.0
    /// The least time between the starts of two reads: a guest that starts and
    /// stops its stream at will gets no more reads than this allows, and each
    /// read is a shell command in the guest.
    public static let minimumGap = 1.0

    public enum Action: Equatable, Sendable {
        case none
        /// Read now; the driver withdraws any timer first, and the read's end
        /// asks again.
        case read
        /// Read once, this long from now, replacing any timer.
        case arm(after: Double)
        case cancelTimer
    }

    public private(set) var streamRunning = false
    public private(set) var reading = false
    private var again = false
    /// A change the source pushed while a read was out: it is read when that
    /// one returns, whatever `minimumGap` says.
    private var againPushed = false
    private var lastRead: Double?

    public init() {}

    /// The output reported something. Only a stream's start, stop and release
    /// say the media may have changed.
    public mutating func audio(_ event: AudioEvent, now: Double) -> Action {
        switch event {
        case .outputStarted:
            streamRunning = true
            return trigger(now: now)
        case .outputStopped, .outputReleased:
            guard streamRunning else { return .none }
            streamRunning = false
            return trigger(now: now)
        default:
            return .none
        }
    }

    /// A command went to Android.
    public mutating func commandSent() -> Action {
        .arm(after: Self.commandSettle)
    }

    /// The timer fired.
    public mutating func timerFired(now: Double) -> Action {
        trigger(now: now)
    }

    /// The source has something new to read without being asked (the bridge's
    /// stream wrote a frame). The read costs the guest nothing, so it is made
    /// whether or not the sound plays, and the gap between asked reads, which
    /// protects a guest that is asked by a shell command, does not apply: a
    /// frame is at most four a second (`MediaBridgeModel`), and the card that
    /// says what the person just did waits for this read.
    public mutating func sourceChanged(now: Double) -> Action {
        guard !reading else {
            againPushed = true
            return .none
        }
        reading = true
        again = false
        return .read
    }

    /// A read the scheduler asked for returned, or was skipped.
    public mutating func readFinished(now: Double) -> Action {
        reading = false
        if againPushed {
            againPushed = false
            again = false
            reading = true
            return .read
        }
        if again {
            again = false
            return trigger(now: now)
        }
        return streamRunning ? .arm(after: Self.interval) : .none
    }

    /// The guest's run began or ended: nothing of the last one carries over.
    public mutating func reset() -> Action {
        self = MediaReadScheduler()
        return .cancelTimer
    }

    private mutating func trigger(now: Double) -> Action {
        guard !reading else {
            again = true
            return .none
        }
        if let lastRead, now - lastRead < Self.minimumGap {
            // Too soon after the last read: the one that is asked waits for
            // the gap, and reads what is true then.
            again = true
            return .arm(after: Self.minimumGap - max(now - lastRead, 0))
        }
        reading = true
        lastRead = now
        again = false
        return .read
    }
}
