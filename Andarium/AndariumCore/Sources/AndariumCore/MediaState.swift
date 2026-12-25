// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Android's `PlaybackState` codes (`android.media.session.PlaybackState`).
public enum AndroidPlayback {
    public static let none = 0
    public static let stopped = 1
    public static let paused = 2
    public static let playing = 3
    public static let fastForwarding = 4
    public static let rewinding = 5
    public static let buffering = 6
    public static let error = 7
    public static let connecting = 8
    public static let skippingToPrevious = 9
    public static let skippingToNext = 10
    public static let skippingToQueueItem = 11

    /// The states that count as playing: PLAYING, FAST_FORWARDING,
    /// REWINDING, BUFFERING, CONNECTING and the three SKIPPING_TO_*. A code
    /// outside Android's own range is no state.
    public static func isPlaying(_ state: Int) -> Bool {
        switch state {
        case playing, fastForwarding, rewinding, buffering, connecting,
             skippingToPrevious, skippingToNext, skippingToQueueItem:
            true
        default:
            false
        }
    }

    /// The states in which the player waits for something and may be silent
    /// for longer without having stopped.
    public static func isWaiting(_ state: Int) -> Bool {
        state == buffering || state == connecting
    }
}

/// The bits of Android's `PlaybackState.getActions()` the host maps
/// (`PlaybackState.ACTION_*`). Bits it does not name are carried and ignored.
public struct MediaActions: OptionSet, Equatable, Sendable {
    public let rawValue: UInt64
    public init(rawValue: UInt64) { self.rawValue = rawValue }

    public static let stop = MediaActions(rawValue: 1 << 0)
    public static let pause = MediaActions(rawValue: 1 << 1)
    public static let play = MediaActions(rawValue: 1 << 2)
    public static let rewind = MediaActions(rawValue: 1 << 3)
    public static let skipToPrevious = MediaActions(rawValue: 1 << 4)
    public static let skipToNext = MediaActions(rawValue: 1 << 5)
    public static let fastForward = MediaActions(rawValue: 1 << 6)
    public static let seekTo = MediaActions(rawValue: 1 << 8)
    public static let playPause = MediaActions(rawValue: 1 << 9)
}

/// The media session Android's own media key routing would reach, as the host
/// last read it. Every field came from the guest and is untrusted: the dump
/// parser (`MediaSessionDump`) and the bridge's decoder bound each one before
/// they build this, and the text goes through `MediaText` before anything
/// shows it.
public struct MediaSession: Equatable, Sendable {
    /// Where the host read the session: the dump of `dumpsys media_session`,
    /// which gives no duration, no artwork and no seeking, or the media bridge
    /// tool.
    public enum Source: Equatable, Sendable {
        case dump, bridge
    }

    /// `AudioAttributes` usage the session's playback declares:
    /// USAGE_UNKNOWN (0) and USAGE_MEDIA (1) count as media.
    public static let mediaUsages: Set<Int> = [0, 1]
    /// `PlaybackInfo.PLAYBACK_TYPE_LOCAL`; remote (2) is casting.
    public static let localPlayback = 1
    /// The longest an Android package name is (`PackageManager`).
    public static let packageLimit = 255
    /// The longest title, artist or album the host keeps, in UTF-8 bytes: the
    /// bridge's string bound.
    public static let textLimit = 1024

    /// The owning application, validated by `isPackageName`: it names the
    /// session in a command and finds its icon in the host's own cache by
    /// exact match, and is used for nothing else.
    public var package: String
    public var state: Int
    /// The position in milliseconds when `updatedMs` was read, or -1 when the
    /// session does not know it.
    public var positionMs: Int64
    public var speed: Double
    /// Android's elapsed real time in milliseconds when the state was last
    /// updated, or 0 when the host could not read it.
    public var updatedMs: Int64
    public var actions: MediaActions
    public var usage: Int
    public var playbackType: Int
    public var title: String
    public var artist: String
    public var album: String
    /// The track's length in milliseconds, or -1 when the source does not
    /// know it (a dump never does).
    public var durationMs: Int64
    /// The bridge's id for the album art it sent, nil when there is none.
    public var artworkID: UInt32?
    public var source: Source
    /// The host's token of the bridge frame (NOW) this session was built from,
    /// nil for a session the dump read. Every frame the host applies gets a
    /// new one, and every reading of the same frame carries the same one: the
    /// tool's own serial counts from 0 in each stream, so it is not a key. The
    /// tool writes a frame only when the session says something new, so a
    /// reading of the frame the host already holds states no new position.
    public var frame: UInt32?

    public init(
        package: String, state: Int, positionMs: Int64 = -1, speed: Double = 1, updatedMs: Int64 = 0,
        actions: MediaActions = [], usage: Int = 1, playbackType: Int = MediaSession.localPlayback,
        title: String = "", artist: String = "", album: String = "", durationMs: Int64 = -1,
        artworkID: UInt32? = nil, source: Source = .dump, frame: UInt32? = nil
    ) {
        self.package = package
        self.state = state
        self.positionMs = positionMs
        self.speed = speed
        self.updatedMs = updatedMs
        self.actions = actions
        self.usage = usage
        self.playbackType = playbackType
        self.title = title
        self.artist = artist
        self.album = album
        self.durationMs = durationMs
        self.artworkID = artworkID
        self.source = source
        self.frame = frame
    }

    public var isPlaying: Bool { AndroidPlayback.isPlaying(state) }

    /// Whether the host can ask this session to seek: only the bridge can.
    public var canSeek: Bool { source == .bridge }

    /// Whether `text` is a package name the host will use: dot-separated
    /// segments of ASCII letters, digits and underscores, each starting with
    /// a letter or underscore, at most `packageLimit` bytes in all.
    public static func isPackageName(_ text: String) -> Bool {
        let bytes = Array(text.utf8)
        guard !bytes.isEmpty, bytes.count <= packageLimit else { return false }
        var segmentStart = true
        for byte in bytes {
            switch byte {
            case UInt8(ascii: "."):
                if segmentStart { return false }
                segmentStart = true
            case UInt8(ascii: "a")...UInt8(ascii: "z"), UInt8(ascii: "A")...UInt8(ascii: "Z"), UInt8(ascii: "_"):
                segmentStart = false
            case UInt8(ascii: "0")...UInt8(ascii: "9"):
                if segmentStart { return false }
            default:
                return false
            }
        }
        return !segmentStart
    }

    /// What iOS extrapolates the position by: the speed while the state is
    /// playing, else 0, bounded to 16 either way. A session that waits
    /// (buffering, connecting) stands still, and Media3 reports speed 0 there;
    /// a session that plays and reports no speed plays at 1.
    public var playbackRate: Double {
        guard isPlaying, !AndroidPlayback.isWaiting(state) else { return 0 }
        if state == AndroidPlayback.rewinding {
            // Rewinding runs backwards: the sign of the speed it reports, and
            // a rewind that reports none goes back at 1.
            guard speed.isFinite, speed < 0 else { return -1 }
            return max(speed, -Self.speedLimit)
        }
        guard speed.isFinite, speed > 0 else { return 1 }
        return min(speed, Self.speedLimit)
    }

    /// The fastest rate the host passes on.
    static let speedLimit = 16.0
}

/// What the host's audio output reports (`set_audio_activity_callback` of the
/// runtime), as it reaches the policy.
public enum AudioEvent: Equatable, Sendable {
    /// The guest's playback stream started (PCM start). That is a stream
    /// opening, not sound: a stream can play digital silence.
    case outputStarted
    /// The stream stopped, and may start again.
    case outputStopped
    /// The stream was released: Android's output went to standby, or the guest
    /// recovers from an underrun and starts the stream again at once.
    case outputReleased
    /// A running stream has played 60 s of digital silence.
    case silence
    /// The output played sound again after it was reported silent, on any
    /// stream, or its sound device was reset.
    case sound
    /// Another app, a call or Siri took the audio session.
    case interruptionBegan
    /// The interruption ended; `shouldResume` is iOS's own advice.
    case interruptionEnded(shouldResume: Bool)
    /// The route's old device went away (headphones unplugged, Bluetooth
    /// lost).
    case routeLost
}

/// Whether the guest's sound reaches the host's output: the state of its
/// stream, and whether the output is digitally silent.
///
/// Silence is a fact of the output, not of a stream. The runtime reports
/// `silence` once, when a running stream has played 60 s of digital silence,
/// and `sound` at the first audible period after it on any stream, a new one
/// included, and when the sound device is reset. So the output is sounding
/// until `silence` and silent until `sound`; streams that open, stop, release
/// or replace one another change nothing, and a guest that reopens its stream
/// inside each grace stays silent. A guest restart clears it
/// (`MediaState.reset`). `silence` latches whatever the stream is doing: a
/// word about a stream that has just stopped is still a word about the output.
public struct OutputState: Equatable, Sendable {
    /// How recently the stream must have run: Android's output standby
    /// releases the device about this long after the last sound.
    public static let stopWindow = 3.0

    public enum Stream: Equatable, Sendable {
        /// No stream: none started in this run, or the last was released after
        /// its sound window.
        case idle
        case running
        /// The stream stopped at this time, and may start again.
        case stopped(at: Double)
    }

    public internal(set) var stream = Stream.idle
    /// The runtime reported silence, and no sound has been reported since.
    public internal(set) var silent = false

    public init() {}

    /// The stream was released at `now`. A stream that was running stopped at
    /// this moment, and one that stopped within `stopWindow` stopped when it
    /// did: the guest's recovery from an underrun is a stop, a release, a
    /// prepare and a start within milliseconds, and a start inside the window
    /// finds the output as it was, while a standby's release leaves the window
    /// to run out, and a release that comes late does not stretch it. A stream
    /// that stopped earlier, or never ran, has no sound to hold.
    mutating func release(at now: Double) {
        switch stream {
        case .running:
            stream = .stopped(at: now)
        case .stopped(let at) where max(now - at, 0) <= Self.stopWindow:
            break
        case .stopped, .idle:
            stream = .idle
        }
    }

    /// Whether sound reaches the output at `now`: a stream running, or one
    /// that stopped within `stopWindow`, and the output not silent.
    public func isSounding(at now: Double) -> Bool {
        guard !silent else { return false }
        switch stream {
        case .running: return true
        case .stopped(let at): return max(now - at, 0) <= Self.stopWindow
        case .idle: return false
        }
    }

    /// When the output's verdict next changes by itself, so that a policy can
    /// look again then (a time that is `now` itself counts: the verdict
    /// changes just after it); nil when nothing is waiting on time.
    public func soundWindowExpiresAt(at now: Double) -> Double? {
        guard !silent, case .stopped(let at) = stream else { return nil }
        let end = at + Self.stopWindow
        return end >= now ? end : nil
    }
}

/// Why the host believes the session's media plays or is about to, which is
/// what authorises a Pause, and a Play to follow it. A session's last word
/// alone is not evidence: it ages.
public enum ActiveEvidence: Equatable, Sendable {
    case none
    /// A stream runs, audibly, under a session that says it plays.
    case sounding
    /// The stream is not running but the session said it plays, or waits, at
    /// `originAt`, and that stands for `bound` seconds. A frame that repeats
    /// what the session said before does not renew it.
    case fresh(originAt: Double, bound: Double)

    public func isActive(at now: Double) -> Bool {
        switch self {
        case .none: return false
        case .sounding: return true
        case .fresh(let originAt, let bound): return max(now - originAt, 0) <= bound
        }
    }
}

/// Whether the session keeps its card (and its right to wake the guest) after
/// it stopped playing: for `MediaState.cardRetention` from the end of the
/// playing.
public enum CardRetention: Equatable, Sendable {
    case none
    /// The package's media plays now, or stopped within the sound window.
    case playing(package: String)
    /// The package's media played until `endedAt`.
    case kept(package: String, endedAt: Double)
}

/// Android's elapsed real time as the host last read it, with the host's own
/// clock then, so that Android's time now can be told from either.
public struct AndroidClock: Equatable, Sendable {
    public var androidMs: Int64
    public var hostAt: Double

    /// Android's elapsed real time at `now`. It saturates and is never
    /// negative, whatever the guest said.
    public func uptimeMs(at now: Double) -> Int64 {
        let carried = Int64(min(max(now - hostAt, 0), 24 * 3600) * 1000)
        let (sum, overflow) = androidMs.addingReportingOverflow(carried)
        return overflow ? Int64.max : max(sum, 0)
    }
}

/// The one definition of where the session's playback is. A reading anchors
/// it; from there it moves at the session's rate only while the session plays
/// local media AND the guest's output runs AND the output is not silent, and
/// it stands where it was when any of those stops.
public struct PlaybackPosition: Equatable, Sendable {
    /// What the carry from a reading to now is bounded to, a day: a stale or
    /// forged update time cannot throw the figure far.
    public static let carryLimitMs = 24.0 * 3600 * 1000

    struct Advancing: Equatable, Sendable {
        var since: Double
        var rate: Double
    }

    public private(set) var anchorMs: Double
    private var remainingCarryMs: Double
    private var durationMs: Int64
    private var advancing: Advancing?

    init(anchorMs: Double, remainingCarryMs: Double, durationMs: Int64) {
        self.anchorMs = anchorMs
        self.remainingCarryMs = remainingCarryMs
        self.durationMs = durationMs
    }

    public var isAdvancing: Bool { advancing != nil }

    private static func clamp(_ ms: Double, durationMs: Int64) -> Double {
        var value = ms
        if durationMs > 0 { value = min(value, Double(durationMs)) }
        return max(value, 0)
    }

    private func moved(to now: Double) -> (anchorMs: Double, remainingCarryMs: Double) {
        guard let advancing else { return (anchorMs, remainingCarryMs) }
        let used = min(max(now - advancing.since, 0) * 1000, remainingCarryMs)
        return (Self.clamp(anchorMs + used * advancing.rate, durationMs: durationMs), max(remainingCarryMs - used, 0))
    }

    /// Counts the time the position moved up to `now`, before a change.
    mutating func freeze(at now: Double) {
        guard advancing != nil else { return }
        (anchorMs, remainingCarryMs) = moved(to: now)
        advancing = nil
    }

    /// A title or another field changed under a reading that did not: the
    /// position stays where it is, within the new duration.
    mutating func keep(durationMs newDuration: Int64) {
        durationMs = newDuration
        anchorMs = Self.clamp(anchorMs, durationMs: newDuration)
    }

    mutating func advance(from now: Double, rate: Double) { advancing = Advancing(since: now, rate: rate) }
    mutating func stand() { advancing = nil }

    public func seconds(at now: Double) -> Double { moved(to: now).anchorMs / 1000 }

    static func reading(of session: MediaSession, carryMs: Double) -> PlaybackPosition {
        PlaybackPosition(
            anchorMs: clamp(Double(session.positionMs) + carryMs * session.playbackRate, durationMs: session.durationMs),
            remainingCarryMs: max(carryLimitMs - carryMs, 0), durationMs: session.durationMs)
    }
}

/// What the host knows of Android's media: the chosen session as last read,
/// the output's state, and what follows from them, kept as facts that carry
/// their own age. A value that the policy and the Now Playing plan both read,
/// with every time on one monotonic clock the caller supplies.
public struct MediaState: Equatable, Sendable {
    /// How long a session that played keeps its card, from when it stopped
    /// playing (`isPlayingNow`).
    public static let cardRetention = 10.0 * 60
    /// How long a reading of the session stands as the guest's word on the
    /// host's clock: four of the reader's intervals. A refresh that stalls,
    /// fails or cannot be read renews nothing, so a session that was last read
    /// playing does not keep the guest running for longer than this.
    public static let readingLifetime = 40.0
    /// How long a Play or Pause the host sent stands as what the session will
    /// do, for a Toggle, when the guest has not said otherwise.
    public static let commandBound = 2.0

    /// A Play (`plays`) or a Pause the host sent at `at`, with the session the
    /// host held then.
    public struct SentTransport: Equatable, Sendable {
        public var plays: Bool
        public var at: Double
        var session: MediaSession?
        /// The session has said it moved to the state the host asked for.
        var answered = false
    }

    public private(set) var session: MediaSession?
    /// When the guest last told the host its session (`update`): nil until it
    /// does, and again once the guest is quiesced (what was read before the
    /// pause is no word on what plays after the wake).
    public private(set) var readAt: Double?
    public private(set) var output = OutputState()
    public private(set) var evidence = ActiveEvidence.none
    public private(set) var card = CardRetention.none
    /// The session an interruption holds: its card stands for as long as the
    /// interruption does, however long that is. Set by the machine.
    public internal(set) var held: String?
    public private(set) var position: PlaybackPosition?
    public private(set) var androidClock: AndroidClock?
    /// The last Play or Pause the host sent, until the guest answers or
    /// `commandBound` passes: what a Toggle that comes meanwhile decides from.
    public private(set) var transport: SentTransport?
    /// When a frame last said something new of media that plays: the session
    /// began to play, was selected, or began to wait. What a stream that is
    /// released silent falls back to, since no sound ended with it.
    private var wordAt: Double?
    /// When sound last stopped (a stream that was audible stopped or was
    /// released).
    private var soundEndedAt: Double?

    public init() {}

    /// What a silent stream's release falls back to: the later of the
    /// session's last word and the last sound that stopped.
    var fallbackEvidenceAt: Double? { [wordAt, soundEndedAt].compactMap { $0 }.max() }

    // MARK: Questions

    /// Whether the guest told the host its session within `readingLifetime`.
    public func readingIsCurrent(at now: Double) -> Bool {
        guard let readAt else { return false }
        return max(now - readAt, 0) <= Self.readingLifetime
    }

    /// When the reading stops being current, or nil when none stands.
    public var readingExpiresAt: Double? { readAt.map { $0 + Self.readingLifetime } }

    /// Whether the session says Android's media plays, whether or not sound
    /// reaches the output just now.
    public var sessionPlaysMedia: Bool { session.map { MediaRule.refusal(of: $0) == nil } ?? false }

    /// Whether the session plays and its sound reaches the output at `now`:
    /// the one state the card and the wake read.
    public func isPlayingNow(at now: Double) -> Bool {
        guard let session, MediaRule.refusal(of: session) == nil else { return false }
        return output.isSounding(at: now)
    }

    /// Whether a Toggle at `now` finds the session playing: what the host last
    /// asked of it while the guest has not answered, else `isPlayingNow`. The
    /// guest takes a moment to do what it was asked and to say so (a pause is
    /// heard on the output for longer still), and a second Toggle that finds the
    /// state the first one found would ask for the same thing twice.
    public func togglePlays(at now: Double) -> Bool {
        if let transport, max(now - transport.at, 0) <= Self.commandBound { return transport.plays }
        return isPlayingNow(at: now)
    }

    /// The host sent `op` to the session at `now`. Only a Play or a Pause says
    /// what the session will do next.
    public mutating func commandSent(_ op: AndroidMediaOp, at now: Double) {
        switch op {
        case .play: transport = SentTransport(plays: true, at: now, session: session)
        case .pause: transport = SentTransport(plays: false, at: now, session: session)
        default: break
        }
    }

    /// Whether a session that is not playing still has its card: its media
    /// played within `cardRetention` of `now`, and the session is still the
    /// app that played.
    public func cardIsKept(at now: Double) -> Bool {
        guard let session, MediaRule.mediaRefusal(of: session) == nil else { return false }
        if isPlayingNow(at: now) { return true }
        if held == session.package { return true }
        switch card {
        case .none:
            return false
        case .playing(let package):
            guard package == session.package, case .stopped(let at) = output.stream else { return false }
            return max(now - (at + OutputState.stopWindow), 0) <= Self.cardRetention
        case .kept(let package, let endedAt):
            return package == session.package && max(now - endedAt, 0) <= Self.cardRetention
        }
    }

    /// Whether the host has current reason to believe the media plays.
    /// A silent output masks it, except for a session that waits with no
    /// stream running: it is silent as a matter of course, and its wait is
    /// the evidence.
    public func isActive(at now: Double) -> Bool {
        if output.silent {
            guard let session, AndroidPlayback.isWaiting(session.state), output.stream != .running,
                  case .fresh = evidence else { return false }
        }
        return evidence.isActive(at: now)
    }

    /// Android's elapsed real time at `now` on the host's clock, from the
    /// reading that told it; nil when nothing did.
    public func androidUptimeMs(at now: Double) -> Int64? { androidClock?.uptimeMs(at: now) }

    /// The session's position now, in seconds, or nil when it does not know
    /// it. The one definition: a Now Playing card and a relative skip both
    /// read it.
    public func positionSeconds(at now: Double) -> Double? { position?.seconds(at: now) }

    /// Whether the position moves: the guest's output runs, not silent, under
    /// a session that plays local media at a rate.
    private var positionMoves: Bool {
        guard let session, MediaRule.mediaRefusal(of: session) == nil else { return false }
        return session.playbackRate != 0 && output.stream == .running && !output.silent
    }

    // MARK: Changes

    /// The session the host reads now, or nil when there is none. `uptimeMs`
    /// is Android's elapsed real time when it was read; the guest's figure is
    /// untrusted, and a negative one is not a time. `guestLive` says the guest
    /// runs: a session read of a guest that is quiesced is no evidence.
    public mutating func update(session newSession: MediaSession?, uptimeMs: Int64? = nil, guestLive: Bool = true, at now: Double) {
        begin(at: now)
        let old = session
        session = newSession
        readAt = now
        // What the host asked stands until another session is selected or the
        // session contradicts it. A frame that carries news of the state the
        // host saw when it asked (a title, a position, artwork, the session
        // that has not obeyed yet) is no answer: a Toggle after it still
        // resolves against the Pause or the Play. The first frame in the state
        // asked for is the answer; one that leaves it afterwards, or leaves a
        // state that was already the one asked for, contradicts the host.
        if var sent = transport, newSession != sent.session {
            if let new = newSession, new.package == sent.session?.package {
                let seen = sent.session?.isPlaying
                if new.isPlaying == sent.plays {
                    sent.answered = sent.answered || seen != sent.plays
                    transport = sent
                } else if sent.answered || seen == sent.plays {
                    transport = nil
                }
            } else {
                transport = nil
            }
        }
        // Selecting another session ends what the first one kept: its card
        // does not come back when it is selected again.
        if old?.package != newSession?.package { card = .none }
        if let uptimeMs, uptimeMs >= 0 { androidClock = AndroidClock(androidMs: uptimeMs, hostAt: now) }
        anchor(old: old, new: newSession, uptimeMs: uptimeMs, at: now)
        reviseEvidence(old: old, new: newSession, guestLive: guestLive, at: now)
        end(at: now)
    }

    public mutating func apply(_ event: AudioEvent, guestLive: Bool = true, at now: Double) {
        begin(at: now)
        let playsMedia = sessionPlaysMedia
        switch event {
        case .outputStarted:
            // A start that reaches a guest already quiesced says nothing.
            guard guestLive else { break }
            output.stream = .running
            evidence = playsMedia ? .sounding : evidence
        case .outputStopped:
            guard output.stream == .running else { break }
            output.stream = .stopped(at: now)
            if evidence == .sounding { evidence = soundEnded(at: now) }
        case .outputReleased:
            let wasRunning = output.stream == .running
            output.release(at: now)
            if wasRunning, evidence == .sounding { evidence = soundEnded(at: now) }
        case .silence:
            // The output is silent as a level: it masks the evidence (see
            // `isActive`) and does not end it, so a silence that a slow
            // receiver merged with the sound after it changes nothing.
            output.silent = true
        case .sound:
            output.silent = false
            if guestLive, output.stream == .running, playsMedia { evidence = .sounding }
        case .interruptionBegan, .interruptionEnded, .routeLost:
            break
        }
        end(at: now)
    }

    /// The guest was quiesced at `now`: nothing plays, and what plays after
    /// the wake is new.
    public mutating func quiesced(at now: Double) {
        begin(at: now)
        output.stream = .idle
        evidence = .none
        wordAt = nil
        soundEndedAt = nil
        readAt = nil
        transport = nil
        end(at: now)
    }

    /// What a stream that ended leaves as evidence: sound that stopped is
    /// reason to believe for the session's grace; a silent stream stopped no
    /// sound, so the later of what the session said last and when sound last
    /// stopped is all there is.
    private mutating func soundEnded(at now: Double) -> ActiveEvidence {
        let bound = MediaRule.grace(for: session)
        guard output.silent else {
            soundEndedAt = now
            return .fresh(originAt: now, bound: bound)
        }
        guard let origin = [wordAt, soundEndedAt].compactMap({ $0 }).max() else { return .none }
        return .fresh(originAt: origin, bound: bound)
    }

    /// Nothing is known: the run ended, or the guest restarted.
    public mutating func reset() { self = MediaState() }

    // MARK: Bookkeeping around a change

    /// Before a change: age what ages, credit the card for what played until
    /// now, and count the time the position moved.
    private mutating func begin(at now: Double) {
        if case .fresh(let originAt, let bound) = evidence, max(now - originAt, 0) > bound { evidence = .none }
        if let session, isPlayingNow(at: now) {
            card = .kept(package: session.package, endedAt: now)
        } else if case .playing(let package) = card, case .stopped(let at) = output.stream,
                  max(now - at, 0) > OutputState.stopWindow {
            card = .kept(package: package, endedAt: at + OutputState.stopWindow)
        }
        position?.freeze(at: now)
    }

    /// After a change: the card follows what plays, and the position moves
    /// again if it should.
    private mutating func end(at now: Double) {
        if let session, isPlayingNow(at: now) {
            card = .playing(package: session.package)
        } else if let session, MediaRule.mediaRefusal(of: session) == nil {
            if case .playing(let package) = card {
                card = package == session.package ? .kept(package: package, endedAt: now) : .none
            }
        } else {
            card = .none
        }
        if positionMoves, let session { position?.advance(from: now, rate: session.playbackRate) } else { position?.stand() }
    }

    /// Anchors the position on a reading. A session that states when its
    /// position was taken (the dump's `updated`) is carried to the Android
    /// time it was read at; one that states none (a frame of the media bridge)
    /// states its position as of the host's reading. A reading that changes
    /// nothing of the position, a title say, keeps the position as it has
    /// come to stand, and so does a reading of the frame the host already
    /// holds: the frame's figure is where the position was when it was
    /// written, so anchoring on it again would step the position back.
    private mutating func anchor(old: MediaSession?, new: MediaSession?, uptimeMs: Int64?, at now: Double) {
        guard let new, new.positionMs >= 0 else {
            position = nil
            return
        }
        if let frame = new.frame, position != nil, let old, old.frame == frame, old.package == new.package {
            position?.keep(durationMs: new.durationMs)
            return
        }
        if uptimeMs == nil, new.updatedMs > 0, position != nil, let old,
           old.package == new.package, old.state == new.state, old.positionMs == new.positionMs,
           old.updatedMs == new.updatedMs, old.speed == new.speed {
            position?.keep(durationMs: new.durationMs)
            return
        }
        var carryMs = 0.0
        if new.updatedMs > 0, new.playbackRate != 0 {
            let reference = (uptimeMs.map { $0 >= 0 } ?? false) ? uptimeMs : androidClock?.uptimeMs(at: now)
            // Both times are positive here, so the difference cannot overflow.
            if let reference, reference > new.updatedMs {
                carryMs = min(Double(reference - new.updatedMs), PlaybackPosition.carryLimitMs)
            }
        }
        position = PlaybackPosition.reading(of: new, carryMs: carryMs)
    }

    /// What a read of the session says of whether the media plays. A frame
    /// that says what the last one said renews nothing, and a wait that
    /// begins is new whatever the session said before it.
    private mutating func reviseEvidence(old: MediaSession?, new: MediaSession?, guestLive: Bool, at now: Double) {
        guard guestLive, let new, MediaRule.refusal(of: new) == nil else {
            evidence = .none
            wordAt = nil
            soundEndedAt = nil
            return
        }
        let becameWaiting = AndroidPlayback.isWaiting(new.state)
            && !(old.map { AndroidPlayback.isWaiting($0.state) } ?? false)
        let said = old == nil || old?.package != new.package || old?.isPlaying == false || becameWaiting
        if said { wordAt = now }
        if output.stream == .running {
            evidence = .sounding
            return
        }
        let bound = MediaRule.grace(for: new)
        switch evidence {
        case .fresh(let originAt, _):
            evidence = .fresh(originAt: old?.package == new.package && !becameWaiting ? originAt : now, bound: bound)
        case .sounding:
            evidence = .fresh(originAt: now, bound: bound)
        case .none:
            if said { evidence = .fresh(originAt: now, bound: bound) }
        }
    }
}
