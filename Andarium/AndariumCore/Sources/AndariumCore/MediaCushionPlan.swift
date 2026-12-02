// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What the host tells the output about the media its cushion holds
/// (`audio_cushion_command` of the runtime; the raw values are its
/// `KERNARIUM_RUNTIME_AUDIO_CUSHION_*`).
public enum CushionCommand: Int, Equatable, Sendable {
    /// The media was paused: the output stops playing and keeps what it holds.
    case hold = 1
    /// The media plays again: the output plays on from where it stopped.
    case resume = 2
    /// A seek, a skip or a track change: the output drops the sound it holds
    /// ahead of the guest.
    case flush = 3
}

/// When the host tells the output's media cushion to hold, resume or flush,
/// from what the host asks of the guest's media (the operation the machine
/// sent, whoever wanted it: a Lock Screen command, a wake, an interruption)
/// and what the guest's own session says. Like the rest of the
/// policy it is a pure value: nothing here calls the runtime, a timer or the
/// clock.
///
/// The cushion holds seconds of sound the guest was told is played, so a
/// pause that waited for the guest to stop writing would be heard seconds
/// late, and a seek or a track change would play the old sound first. The
/// rules, which `BackgroundMediaMachine` asks at every input while the output
/// keeps a cushion:
///
/// - A Pause that goes out holds at once, and a Play that goes out resumes at
///   once. The guest's session answers the Pause with a paused state; a session
///   that still says playing after `pauseAnswerBound` of the guest's running
///   time is a Pause the guest did not obey, and the hold ends (`recheck`), so
///   a refused Pause never leaves the output silent. A guest that is not
///   running (the host suspended it) has refused nothing: the time it was
///   stopped is not counted.
/// - A session that goes from playing to paused holds too, whoever paused it
///   (the guest's own controls, a call, an interruption the policy answered),
///   also within the last seconds of a track, and one that plays again
///   resumes.
/// - A skip, a seek, a fast forward and a rewind that go out flush at once,
///   once: what the guest reports of them later flushes nothing more. Another
///   application's session flushes too, and so does a change of names over a
///   reading that had said paused while the output is held: another track was
///   picked, and the sound held is the old one's. Over a reading that played
///   it flushes nothing, held or not: the track went on to the next, whichever
///   the Pause or the advance came first, or a skip was made inside the
///   guest's own controls, which plays up to the depth of the old sound first.
///   A new length of the same track is a correction, no seek.
/// - A position the guest reports never flushes: a seek made inside the
///   guest's own controls plays up to the depth of the sound it held first. The
///   guest counts sound it could not give the held output, and sound a flush
///   dropped, as written, so its account of where it is runs ahead of the
///   sound around a Pause, a Play and a flush, and no position tells that from
///   a seek.
/// - A Stop that goes out while the media plays plays out quietly. Held sound
///   is dropped (and the hold ends) by a stop, a session that is gone, another
///   application's session, the end of the run and the mode that switches the
///   media off; a session that is gone in the middle of a track drops its
///   sound too, and one that ends at its end plays out.
struct CushionPlan: Equatable, Sendable {
    /// How long the guest has to answer the person's Pause with a paused
    /// state, in seconds of its running time.
    static let pauseAnswerBound = 3.0
    /// What is left of a bound that was reached, in seconds, so that a timer
    /// armed for the rest, and read back, finds it spent.
    private static let boundSlack = 1e-6
    /// A session that is gone within the cushion's depth plus this much of the
    /// track's end plays the sound out, in milliseconds.
    static let tailMarginMilliseconds: Int64 = 2000

    /// The output is held: the media was paused and its sound is kept.
    private(set) var held = false
    /// The person paused and the guest has not yet said paused; until it does
    /// (or `pauseAnswerBound` passes), a session that says playing is a
    /// reading from before the Pause.
    private(set) var awaitingGuest = false
    /// Whether the guest runs, as the machine's run clock says: a guest that
    /// the host suspended cannot answer.
    private(set) var guestRunning = true
    /// The guest's running time since the Pause up to `runStarted`, and the
    /// host's time at which it ran again.
    private var ranBefore = 0.0
    private var runStarted = 0.0
    /// The host's time at which the reading the plan holds was first seen
    /// (`seenFrame`): the position of a bridge reading, which carries no
    /// Android clock, counts on from there.
    private var seenAt = 0.0
    private var seenFrame: UInt32?
    /// When the host asked the guest to stop what played: the answer and the
    /// session's removal that follow are the end of that sound, which plays
    /// out.
    private var stoppedAt: Double?

    /// How long the host's Stop is remembered for the session's answer and
    /// removal, in seconds.
    static let stopAnswerBound = 10.0

    /// What the host asked of the guest's media, the operation the machine
    /// accepted: the one decision of a command, a toggle or a queued wake.
    mutating func sent(_ op: AndroidMediaOp, at now: Double) -> [CushionCommand] {
        stoppedAt = op == .stop && !held ? now : nil
        switch op {
        case .pause:
            return hold(byPerson: true, at: now)
        case .play:
            return release()
        case .stop:
            // The sound plays out quietly; sound held for a pause is dropped.
            return held ? discard() : []
        case .next, .previous, .fastForward, .rewind, .seek:
            return [.flush]
        }
    }

    /// A reading of the guest's session, from `old` (the one the host held)
    /// to `new`, `depthMilliseconds` being the cushion's depth.
    mutating func session(
        from old: MediaSession?, to new: MediaSession?, depthMilliseconds depth: Int, at now: Double
    ) -> [CushionCommand] {
        let tail = Int64(depth) + Self.tailMarginMilliseconds
        defer { note(new, at: now) }
        let stopped = stoppedAt.map { now - $0 <= Self.stopAnswerBound } ?? false
        guard let new else {
            // The session is gone. Sound held for a pause, and the sound of a
            // track that was cut off in the middle, is not for another
            // session; one that played to its end, or that the host stopped,
            // has its last seconds heard.
            stoppedAt = nil
            if held { return discard() }
            guard let old, !stopped, old.isPlaying || old.state == AndroidPlayback.paused,
                !Self.nearEnd(old, at: carried(old, at: now), within: tail)
            else { return [] }
            return [.flush]
        }
        var commands: [CushionCommand] = []
        guard let old, old.package == new.package else {
            // Another application's session replaces the one that played (or
            // the first one is read): its sound is not played on, and a Stop
            // was for the session it was sent to.
            stoppedAt = nil
            if old != nil { commands.append(.flush) }
            commands += release()
            return commands
        }
        // The session that answered the Stop with its stopped reading has
        // done with it.
        if new.state == AndroidPlayback.stopped { stoppedAt = nil }
        // Names that change over a reading that had said paused, with the
        // output held, are another track picked: the sound held is the old
        // one's. Over a reading that played they are the track's own end or a
        // skip made in the guest's controls, however late the notice came and
        // whichever the Pause or the advance came first: no position is
        // asked. A reading that stops goes on to nothing, and a Play after it
        // starts afresh.
        if held, old.state == AndroidPlayback.paused, Self.renamed(old, new),
            new.isPlaying || new.state == AndroidPlayback.paused
        {
            commands.append(.flush)
        }
        if new.isPlaying {
            if held, !awaitingGuest { commands += release() }
        } else {
            awaitingGuest = false
            if new.state == AndroidPlayback.paused {
                if !held, old.isPlaying { commands += hold(byPerson: false, at: now) }
            } else if held {
                // The guest stopped (or lost) what was paused: its sound is
                // not for a later Play.
                commands += discard()
            }
        }
        return commands
    }

    /// The guest began or stopped running: the host suspended it, or woke it.
    /// Only the time it runs counts towards the answer to a Pause.
    mutating func guest(running: Bool, at now: Double) {
        guard running != guestRunning else { return }
        guestRunning = running
        if running {
            runStarted = now
        } else {
            ranBefore += max(now - runStarted, 0)
        }
    }

    /// How much of `pauseAnswerBound` the guest still has, in seconds of its
    /// running time.
    func answerRemaining(at now: Double) -> Double {
        let ran = ranBefore + (guestRunning ? max(now - runStarted, 0) : 0)
        return max(Self.pauseAnswerBound - ran, 0)
    }

    /// The person's Pause had `pauseAnswerBound` of the guest's running time
    /// to be answered: a session that still says playing did not obey it.
    mutating func recheck(_ session: MediaSession?, at now: Double) -> [CushionCommand] {
        guard held, awaitingGuest, answerRemaining(at: now) <= Self.boundSlack else { return [] }
        awaitingGuest = false
        guard session?.isPlaying == true else { return [] }
        return release()
    }

    /// The guest's run began, ended or restarted: nothing of what was held
    /// belongs to the next one.
    mutating func runEnded() -> [CushionCommand] {
        stoppedAt = nil
        return discard()
    }

    /// The media is no more the cushion's (the Keep media playing mode is
    /// off, a stop, a session that is gone): what it holds is dropped, and
    /// the hold ends, so that no Play finds sound that is no one's.
    mutating func discard() -> [CushionCommand] {
        guard held else { return [] }
        return [.flush] + release()
    }

    private mutating func hold(byPerson: Bool, at now: Double) -> [CushionCommand] {
        guard !held else { return [] }
        held = true
        awaitingGuest = byPerson
        ranBefore = 0
        runStarted = now
        return [.hold]
    }

    private mutating func release() -> [CushionCommand] {
        awaitingGuest = false
        guard held else { return [] }
        held = false
        return [.resume]
    }

    // MARK: What a reading says

    /// The position of `old` at the host's time `now`.
    private func carried(_ old: MediaSession, at now: Double) -> Int64? {
        guard old.positionMs >= 0 else { return nil }
        guard old.isPlaying, old.updatedMs <= 0, now > seenAt else { return old.positionMs }
        return old.positionMs + Int64(((now - seenAt) * 1000 * old.playbackRate).rounded())
    }

    /// Remembers when the reading was first seen: a reading of a frame the
    /// plan has seen states no new position.
    private mutating func note(_ session: MediaSession?, at now: Double) {
        guard let session else {
            seenFrame = nil
            return
        }
        if session.frame == nil || session.frame != seenFrame {
            seenAt = now
            seenFrame = session.frame
        }
    }

    /// Whether the reading's track is within `tail` milliseconds of its end at
    /// `position`: a track whose length the host does not know has no end to be
    /// near.
    private static func nearEnd(_ session: MediaSession, at position: Int64?, within tail: Int64) -> Bool {
        guard session.durationMs > 0, let position else { return false }
        return session.durationMs - position <= tail
    }

    /// What names the track changed: a new length alone is its metadata arriving late.
    private static func renamed(_ old: MediaSession, _ new: MediaSession) -> Bool {
        old.title != new.title || old.artist != new.artist || old.album != new.album
    }
}
