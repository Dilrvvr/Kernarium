// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The text of a media session as the host shows it, cleaned of what the
/// guest could use to mislead: the guest's apps choose every character, and a
/// rooted guest chooses the whole string.
///
/// What the cleaning does, in order:
///
/// 1. Only the first `scalarLimit` Unicode scalars are read, so the work is
///    bounded whatever the guest sent.
/// 2. The text is normalised to NFC.
/// 3. Each run of white space (Unicode `White_Space`, which includes tab, line
///    feed, the line and paragraph separators and the no-break space) becomes
///    one space, and the text is trimmed.
/// 4. Every other control character is removed, and every format character
///    (`Cf`) except the zero-width joiner and non-joiner: the bidirectional
///    embeddings, overrides and isolates (U+202A to U+202E, U+2066 to U+2069),
///    the marks and the zero-width characters, the tag characters.
/// 5. A run of more than `markRunLimit` combining marks (non-spacing, spacing
///    and enclosing) and joiners is cut at that many; joiners in the run count
///    and do not end it.
/// 6. The text is cut to `graphemeLimit` grapheme clusters, then trimmed
///    again.
///
/// `shown` also refuses a text with no visible content (only marks, joiners,
/// variation selectors and fillers), so that a title that draws nothing falls
/// back to the app's label.
public enum MediaText {
    /// The most grapheme clusters a title, artist or album keeps.
    public static let graphemeLimit = 200
    /// The most scalars of the guest's text that are read.
    public static let scalarLimit = 2048
    /// The most combining marks that follow one another.
    public static let markRunLimit = 8

    private static let joiner: UInt32 = 0x200D
    private static let nonJoiner: UInt32 = 0x200C

    public static func sanitized(_ text: String) -> String {
        let bounded = String(String.UnicodeScalarView(text.unicodeScalars.prefix(scalarLimit)))
        let normalised = bounded.precomposedStringWithCanonicalMapping

        var out = String.UnicodeScalarView()
        var pendingSpace = false
        var markRun = 0
        for scalar in normalised.unicodeScalars {
            if scalar.properties.isWhitespace {
                if !out.isEmpty { pendingSpace = true }
                markRun = 0
                continue
            }
            switch scalar.properties.generalCategory {
            case .control:
                continue
            case .format:
                // Zero-width joiner and non-joiner build emoji and join
                // letters of some scripts; they mean nothing before a first
                // visible character.
                guard scalar.value == joiner || scalar.value == nonJoiner, !out.isEmpty else { continue }
                // A joiner extends the cluster it follows, so it counts in the
                // run of marks and does not end it.
                markRun += 1
                if markRun > markRunLimit { continue }
            case .nonspacingMark, .spacingMark, .enclosingMark:
                markRun += 1
                if markRun > markRunLimit { continue }
            default:
                markRun = 0
            }
            if pendingSpace {
                out.append(" ")
                pendingSpace = false
            }
            out.append(scalar)
        }
        return trimmed(String(String(out).prefix(graphemeLimit)))
    }

    /// Without the white space and the joiners that would end a text.
    private static func trimmed(_ text: String) -> String {
        var scalars = Array(text.unicodeScalars)
        while let last = scalars.last, last == " " || last.value == joiner || last.value == nonJoiner {
            scalars.removeLast()
        }
        var out = String.UnicodeScalarView()
        out.append(contentsOf: scalars)
        return String(out)
    }

    /// `sanitized`, or nil when nothing visible is left of it.
    public static func shown(_ text: String?) -> String? {
        guard let text else { return nil }
        let cleaned = sanitized(text)
        return cleaned.unicodeScalars.contains(where: drawsAlone) ? cleaned : nil
    }

    /// Whether a scalar draws by itself: not a mark, a joiner, a variation
    /// selector, a filler or other default-ignorable character, a blank
    /// braille cell, a space or a control.
    private static func drawsAlone(_ scalar: Unicode.Scalar) -> Bool {
        if scalar.properties.isWhitespace || scalar.properties.isVariationSelector
            || scalar.properties.isDefaultIgnorableCodePoint || scalar.value == 0x2800 {
            return false
        }
        switch scalar.properties.generalCategory {
        case .nonspacingMark, .spacingMark, .enclosingMark, .format, .control, .unassigned,
             .surrogate, .lineSeparator, .paragraphSeparator, .spaceSeparator:
            return false
        default:
            return true
        }
    }
}

/// A command from iOS's remote command center (the Lock Screen, Control
/// Center, AirPods, CarPlay), before the guest's session decides what it
/// means.
public enum RemoteCommand: Equatable, Sendable {
    case play
    case pause
    case togglePlayPause
    case nextTrack
    case previousTrack
    case skipForward(seconds: Double)
    case skipBackward(seconds: Double)
    case changePlaybackPosition(seconds: Double)
    case stop

    /// The command's own kind, for the set of commands a session offers.
    public var kind: RemoteCommands {
        switch self {
        case .play: .play
        case .pause: .pause
        case .togglePlayPause: .togglePlayPause
        case .nextTrack: .nextTrack
        case .previousTrack: .previousTrack
        case .skipForward: .skipForward
        case .skipBackward: .skipBackward
        case .changePlaybackPosition: .changePlaybackPosition
        case .stop: .stop
        }
    }
}

/// The remote commands iOS draws a control for. A command that the session
/// does not offer is disabled, so no button is dead.
public struct RemoteCommands: OptionSet, Equatable, Sendable {
    public let rawValue: Int
    public init(rawValue: Int) { self.rawValue = rawValue }

    public static let play = RemoteCommands(rawValue: 1 << 0)
    public static let pause = RemoteCommands(rawValue: 1 << 1)
    public static let togglePlayPause = RemoteCommands(rawValue: 1 << 2)
    public static let nextTrack = RemoteCommands(rawValue: 1 << 3)
    public static let previousTrack = RemoteCommands(rawValue: 1 << 4)
    public static let skipForward = RemoteCommands(rawValue: 1 << 5)
    public static let skipBackward = RemoteCommands(rawValue: 1 << 6)
    public static let changePlaybackPosition = RemoteCommands(rawValue: 1 << 7)
    public static let stop = RemoteCommands(rawValue: 1 << 8)
}

/// What the host asks of Android's media session for a command.
public enum AndroidMediaOp: Equatable, Sendable {
    case play
    case pause
    case next
    case previous
    case fastForward
    case rewind
    case stop
    /// To a position, in milliseconds: only through the media bridge.
    case seek(positionMs: Int64)

    /// The key `cmd media_session dispatch` takes, nil for an op that needs
    /// the bridge.
    public var dispatchKeyword: String? {
        switch self {
        case .play: "play"
        case .pause: "pause"
        case .next: "next"
        case .previous: "previous"
        case .fastForward: "fast-forward"
        case .rewind: "rewind"
        case .stop: "stop"
        case .seek: nil
        }
    }
}

/// The card a remote command was given for: the session it showed and the
/// guest run it belonged to when iOS handed the command over. A command that
/// waited in a queue meanwhile is for that card, and no other.
public struct RemoteCardBinding: Equatable, Sendable {
    public var package: String
    public var run: Int

    public init(package: String, run: Int) {
        self.package = package
        self.run = run
    }
}

/// What Now Playing shows for Android's media, and which remote commands are
/// on, decided from the cached state and nothing else.
public struct NowPlayingPlan: Equatable, Sendable {
    public enum Playback: Equatable, Sendable {
        case playing
        /// Not playing: the card stays for `MediaState.cardRetention`.
        case paused
    }

    public enum Artwork: Equatable, Sendable {
        /// The album art the bridge sent, by its id.
        case albumArt(id: UInt32)
        /// The owning app's icon, found in the host's own cache by this exact
        /// package name; Andarium's own icon where there is none.
        case appIcon(package: String)
    }

    /// Podcast-style skip: iOS asks for 15 seconds.
    public static let skipInterval = 15.0
    /// The bounds on a skip or a seek an iOS command asks for, in seconds.
    static let skipBounds = 1.0...300.0

    public var package: String
    public var title: String?
    public var artist: String?
    public var album: String?
    public var playback: Playback
    public var elapsedSeconds: Double?
    /// The speed while playing, else 0.
    public var rate: Double
    public var durationSeconds: Double?
    public var isLiveStream: Bool
    public var artwork: Artwork
    public var commands: RemoteCommands

    /// The card for `state` at `now`, or nil when none shows.
    ///
    /// - `appLabel` is the owning app's label where the host knows it, and
    ///   stands for an empty title.
    ///
    /// No card shows in the Pause mode, without a session, or for a session
    /// that is not local media. A session that is not playing, or whose sound
    /// does not reach the output, keeps its card, paused, for
    /// `MediaState.cardRetention` after it last played.
    /// How often a paused card is looked at again: it goes by itself, ten
    /// minutes after the media last played.
    public static let pausedLook = 60.0
    /// Added to the end of the sound window, so that the look comes after it.
    public static let lookSlack = 0.05

    /// How long from `now` until the card may change with no input, or nil
    /// when nothing waits on time: the sound window of a stream that stopped
    /// ends (and the card that said playing then says paused), and a paused
    /// card ages out. The owner looks again after this long.
    public static func look(after plan: NowPlayingPlan?, state: MediaState, now: Double) -> Double? {
        var delays: [Double] = []
        if plan?.playback == .paused { delays.append(pausedLook) }
        if plan != nil, let end = state.output.soundWindowExpiresAt(at: now) {
            delays.append(max(end - now, 0) + lookSlack)
        }
        return delays.min()
    }

    /// The session whose card shows at `now`, or nil when none does.
    private static func cardSession(state: MediaState, mode: BackgroundMode, now: Double) -> MediaSession? {
        guard mode.passesMediaThrough, let session = state.session else { return nil }
        guard MediaRule.mediaRefusal(of: session) == nil else { return nil }
        guard state.cardIsKept(at: now) else { return nil }
        return session
    }

    /// Whether a card shows and says paused. The output's rest follows it
    /// only where the guest's own session also says it does not play (the
    /// machine's `syncMediaPaused`): a card that says paused for a long
    /// silence is no word of the guest's.
    public static func showsPaused(state: MediaState, mode: BackgroundMode, now: Double) -> Bool {
        cardSession(state: state, mode: mode, now: now) != nil && !state.isPlayingNow(at: now)
    }

    public static func make(
        state: MediaState, mode: BackgroundMode, now: Double, appLabel: String? = nil
    ) -> NowPlayingPlan? {
        guard let session = cardSession(state: state, mode: mode, now: now) else { return nil }
        // One effective state for the card, the Toggle and the wake: a
        // session that says it plays while no sound reaches the output (a
        // guest paused behind the edge, or one stuck playing) shows as
        // paused, and iOS must not run a clock that nothing drives.
        let playing = state.isPlayingNow(at: now)
        return NowPlayingPlan(
            package: session.package,
            title: MediaText.shown(session.title) ?? MediaText.shown(appLabel),
            artist: MediaText.shown(session.artist),
            album: MediaText.shown(session.album),
            playback: playing ? .playing : .paused,
            elapsedSeconds: state.positionSeconds(at: now),
            rate: playing ? session.playbackRate : 0,
            durationSeconds: session.durationMs > 0 ? Double(session.durationMs) / 1000 : nil,
            isLiveStream: session.source == .bridge && session.durationMs <= 0,
            artwork: session.artworkID.map { .albumArt(id: $0) } ?? .appIcon(package: session.package),
            commands: commands(for: session))
    }

    /// The remote commands the session offers. Each Android action turns one
    /// command on:
    ///
    /// - play and pause follow PLAY, PAUSE and PLAY_PAUSE (which is both);
    ///   the toggle needs any of them.
    /// - next and previous follow SKIP_TO_NEXT and SKIP_TO_PREVIOUS.
    /// - skips of 15 seconds are for a session that has neither next nor
    ///   previous: FAST_FORWARD and REWIND, or SEEK_TO where the bridge can
    ///   seek.
    /// - the scrubber needs SEEK_TO, the bridge and a known duration.
    /// - stop follows STOP.
    public static func commands(for session: MediaSession) -> RemoteCommands {
        let actions = session.actions
        var commands: RemoteCommands = []
        if actions.contains(.play) || actions.contains(.playPause) { commands.insert(.play) }
        if actions.contains(.pause) || actions.contains(.playPause) { commands.insert(.pause) }
        if !actions.isDisjoint(with: [.play, .pause, .playPause]) { commands.insert(.togglePlayPause) }
        let hasNext = actions.contains(.skipToNext)
        let hasPrevious = actions.contains(.skipToPrevious)
        if hasNext { commands.insert(.nextTrack) }
        if hasPrevious { commands.insert(.previousTrack) }
        let seeks = actions.contains(.seekTo) && session.canSeek
        if !hasNext && !hasPrevious {
            if actions.contains(.fastForward) || seeks { commands.insert(.skipForward) }
            if actions.contains(.rewind) || seeks { commands.insert(.skipBackward) }
        }
        if seeks && session.durationMs > 0 { commands.insert(.changePlaybackPosition) }
        if actions.contains(.stop) { commands.insert(.stop) }
        return commands
    }

    /// What to ask Android's session for `command` at `now`, or nil when the
    /// session does not offer it. It is resolved when the command is given, not
    /// when it was queued:
    ///
    /// - the toggle follows the effective state (`MediaState.togglePlays`: what
    ///   the host last asked of the session until it answers, else what plays
    ///   now): a session that plays pauses, one that does not plays, and a
    ///   session that offers only the other does nothing.
    /// - a skip becomes the session's fast forward or rewind when it has one,
    ///   else a seek from the position carried to `now`.
    public static func op(for command: RemoteCommand, state: MediaState, now: Double) -> AndroidMediaOp? {
        guard let session = state.session else { return nil }
        let offered = commands(for: session)
        guard offered.contains(command.kind) else { return nil }
        switch command {
        case .play: return .play
        case .pause: return .pause
        case .togglePlayPause:
            if state.togglePlays(at: now) { return offered.contains(.pause) ? .pause : nil }
            return offered.contains(.play) ? .play : nil
        case .nextTrack: return .next
        case .previousTrack: return .previous
        case .stop: return .stop
        case .skipForward(let seconds):
            if session.actions.contains(.fastForward) { return .fastForward }
            return seek(state, session, now, by: interval(seconds))
        case .skipBackward(let seconds):
            if session.actions.contains(.rewind) { return .rewind }
            return seek(state, session, now, by: -interval(seconds))
        case .changePlaybackPosition(let seconds):
            return seek(session, to: seconds)
        }
    }

    private static func interval(_ seconds: Double) -> Double {
        seconds.isFinite ? min(max(seconds, skipBounds.lowerBound), skipBounds.upperBound) : skipInterval
    }

    private static func seek(_ state: MediaState, _ session: MediaSession, _ now: Double, by delta: Double) -> AndroidMediaOp? {
        guard let elapsed = state.positionSeconds(at: now) else { return nil }
        return seek(session, to: elapsed + delta)
    }

    private static func seek(_ session: MediaSession, to seconds: Double) -> AndroidMediaOp? {
        guard seconds.isFinite else { return nil }
        var milliseconds = seconds * 1000
        if session.durationMs > 0 { milliseconds = min(milliseconds, Double(session.durationMs)) }
        return .seek(positionMs: Int64(min(max(milliseconds, 0), 1e12)))
    }
}
