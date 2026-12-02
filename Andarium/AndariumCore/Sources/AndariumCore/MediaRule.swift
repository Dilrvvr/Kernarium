// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What the run is doing, as the rule's first condition reads it. Each flag
/// is the application's own knowledge of the run.
public struct MediaRunConditions: Equatable, Sendable {
    /// A normal run: not Recovery.
    public var normalRun: Bool
    public var booted: Bool
    public var stopping: Bool
    /// The guest is paused for want of device space.
    public var pausedForSpace: Bool
    public var shuttingDown: Bool

    public init(
        normalRun: Bool = true, booted: Bool = true, stopping: Bool = false,
        pausedForSpace: Bool = false, shuttingDown: Bool = false
    ) {
        self.normalRun = normalRun
        self.booted = booted
        self.stopping = stopping
        self.pausedForSpace = pausedForSpace
        self.shuttingDown = shuttingDown
    }

    /// Whether the run allows media to be kept or asked anything: the rule's
    /// first condition.
    public var allowsMedia: Bool {
        normalRun && booted && !stopping && !pausedForSpace && !shuttingDown
    }
}

/// Why Android's media does not count, which condition of `MediaRule` failed
/// first.
public enum MediaRefusal: Equatable, Sendable {
    case notANormalRun
    case notBooted
    case stopping
    case pausedForSpace
    case shuttingDown
    case noSession
    case notPlaying
    /// Casting: the session's playback is not local.
    case notLocal
    /// A game, a call, an alarm, a notification or an assistant.
    case notMediaUsage
    /// No sound reaches the host's output, or none within the last 3 s.
    case noSound
    /// The stream has been digitally silent for 60 s.
    case silent
    /// The guest has not told its session within `MediaState.readingLifetime`:
    /// what it last said no longer holds.
    case staleReading
}

public enum MediaVerdict: Equatable, Sendable {
    case keep
    case refuse(MediaRefusal)

    public var keeps: Bool { self == .keep }
}

/// What counts as media playback: the rule that decides whether Android keeps
/// running when Andarium leaves the foreground in the media mode, and whether
/// it goes on running afterwards.
///
/// Android keeps running when every one of these holds:
///
/// 1. the run is a normal run, booted, not Recovery, not stopping, not paused
///    for space and not shutting down;
/// 2. the chosen session is in a playing state (`AndroidPlayback.isPlaying`);
/// 3. its playback is local;
/// 4. its usage is UNKNOWN or MEDIA (`MediaSession.mediaUsages`);
/// 5. the guest's output stream ran within the last 3 s and has not been
///    digitally silent for 60 s (`OutputState`: silence stands across streams
///    until the runtime says sound);
/// 6. the guest told the host this session within the last 40 s
///    (`MediaState.readingLifetime`), whether or not a read is outstanding.
///
/// The decision reads the cached state and the host's own audio events and
/// makes no guest call. A call or a game has no session or declares another
/// usage, so none of them counts.
public enum MediaRule {
    /// The first condition that fails, or `.keep`.
    public static func verdict(
        run: MediaRunConditions, state: MediaState, now: Double
    ) -> MediaVerdict {
        if !run.normalRun { return .refuse(.notANormalRun) }
        if !run.booted { return .refuse(.notBooted) }
        if run.stopping { return .refuse(.stopping) }
        if run.pausedForSpace { return .refuse(.pausedForSpace) }
        if run.shuttingDown { return .refuse(.shuttingDown) }
        guard let session = state.session else { return .refuse(.noSession) }
        if let refusal = refusal(of: session) { return .refuse(refusal) }
        if state.output.silent { return .refuse(.silent) }
        if !state.output.isSounding(at: now) { return .refuse(.noSound) }
        if !state.readingIsCurrent(at: now) { return .refuse(.staleReading) }
        return .keep
    }

    /// Conditions 2 to 4, which depend on the session alone: nil when the
    /// session is media that plays. The order is the rule's.
    public static func refusal(of session: MediaSession) -> MediaRefusal? {
        if !session.isPlaying { return .notPlaying }
        return mediaRefusal(of: session)
    }

    /// Conditions 3 and 4: whether the session is local media whatever its
    /// state, which is what its Now Playing card needs while it is paused.
    public static func mediaRefusal(of session: MediaSession) -> MediaRefusal? {
        if session.playbackType != MediaSession.localPlayback { return .notLocal }
        if !MediaSession.mediaUsages.contains(session.usage) { return .notMediaUsage }
        return nil
    }

    /// How long the host waits, once the media stops, for it to start again
    /// before it pauses the guest: 10 s, or 25 s while the session waits for
    /// something (buffering or connecting).
    public static func grace(for session: MediaSession?) -> TimeInterval {
        if let session, AndroidPlayback.isWaiting(session.state) { return waitingGrace }
        return plainGrace
    }

    public static let plainGrace: TimeInterval = 10
    public static let waitingGrace: TimeInterval = 25
}
