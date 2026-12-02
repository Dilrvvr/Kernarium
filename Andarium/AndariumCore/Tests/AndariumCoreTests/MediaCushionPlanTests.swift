// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// When the host tells the output's media cushion to hold, resume or flush:
/// the plan alone (`CushionPlan`), then through the machine that carries it
/// (`BackgroundMediaMachine`).
struct MediaCushionPlanTests {
    private static let depth = 3_000

    /// A track of `duration` ms read at Android's `updated` ms, `position` into
    /// it.
    private func track(
        _ title: String = "Tone", state: Int = AndroidPlayback.playing, position: Int64 = 60_000, updated: Int64 = 100_000,
        duration: Int64 = 240_000, package: String = "com.example.music"
    ) -> MediaSession {
        musicSession(
            package: package, state: state, title: title, positionMs: position, updatedMs: updated,
            durationMs: duration, source: .bridge)
    }

    private func read(
        _ plan: inout CushionPlan, _ old: MediaSession?, _ new: MediaSession?, at now: Double = 10
    ) -> [CushionCommand] {
        plan.session(from: old, to: new, depthMilliseconds: Self.depth, at: now)
    }

    // MARK: What the host asked

    @Test func aPauseHoldsAtOnceAndAPlayResumes() {
        var plan = CushionPlan()
        #expect(plan.sent(.pause, at: 1) == [.hold])
        #expect(plan.held && plan.awaitingGuest)
        #expect(plan.sent(.pause, at: 2) == [], "a second Pause holds nothing more")
        #expect(plan.sent(.play, at: 3) == [.resume])
        #expect(!plan.held && !plan.awaitingGuest)
        #expect(plan.sent(.play, at: 4) == [], "a Play of what is not held says nothing")
    }

    @Test func aSkipAndASeekFlushAndTouchNoHold() {
        for op: AndroidMediaOp in [.next, .previous, .fastForward, .rewind, .seek(positionMs: 90_000)] {
            var plan = CushionPlan()
            #expect(plan.sent(op, at: 1) == [.flush])
            #expect(!plan.held)
        }
        // A seek of a held cushion keeps the hold: the Play resumes the new sound.
        var plan = CushionPlan()
        _ = plan.sent(.pause, at: 1)
        #expect(plan.sent(.next, at: 2) == [.flush])
        #expect(plan.held)
    }

    @Test func aStopPlaysOutQuietlyAndDropsWhatIsHeld() {
        var plan = CushionPlan()
        #expect(plan.sent(.stop, at: 1) == [], "the sound of a stop is not cut")
        _ = plan.sent(.pause, at: 2)
        #expect(plan.sent(.stop, at: 3) == [.flush, .resume])
        #expect(!plan.held)
    }

    // MARK: What the guest's session says

    @Test func aPauseInTheMiddleOfATrackHoldsAndAPlayResumes() {
        var plan = CushionPlan()
        let playing = track()
        let paused = track(state: AndroidPlayback.paused, position: 70_000, updated: 110_000)
        #expect(read(&plan, playing, paused) == [.hold])
        #expect(plan.held && !plan.awaitingGuest)
        let again = track(position: 70_000, updated: 120_000)
        #expect(read(&plan, paused, again) == [.resume])
        #expect(!plan.held)
    }

    @Test func anActualPauseHoldsAlsoNearTheEndOfATrack() {
        var plan = CushionPlan()
        // 2 s from the end, inside the depth and the margin.
        let playing = track(position: 238_000)
        let paused = track(state: AndroidPlayback.paused, position: 239_500, updated: 101_500)
        #expect(read(&plan, playing, paused) == [.hold])
        #expect(plan.held)
        // A pause of a session that states no length holds as well.
        var unknown = CushionPlan()
        let first = musicSession(state: AndroidPlayback.playing, positionMs: 5_000, updatedMs: 100_000)
        let second = musicSession(state: AndroidPlayback.paused, positionMs: 6_000, updatedMs: 101_000)
        #expect(read(&unknown, first, second) == [.hold])
    }

    @Test func aStopOfAPlayingSessionPlaysOutAndOneOfAHeldSessionDropsItsSound() {
        var plan = CushionPlan()
        let stopped = track(state: AndroidPlayback.stopped, position: 70_000, updated: 110_000)
        #expect(read(&plan, track(), stopped) == [], "a stop that plays out is quiet")
        // A session that is held, and then reported stopped: its sound is not
        // for a later Play.
        var held = CushionPlan()
        let paused = track(state: AndroidPlayback.paused, position: 70_000, updated: 110_000)
        #expect(read(&held, track(), paused) == [.hold])
        let gone = track(state: AndroidPlayback.stopped, position: 70_000, updated: 120_000)
        #expect(read(&held, paused, gone) == [.flush, .resume])
        #expect(!held.held)
        #expect(read(&held, gone, track(position: 0, updated: 130_000)) == [], "a later Play finds nothing held")
    }

    @Test func aStopPlaysTheSoundOutThroughItsAnswerAndTheRemoval() {
        // The Stop goes out, the session reads stopped (at 0), then it goes.
        var plan = CushionPlan()
        #expect(plan.sent(.stop, at: 1) == [])
        let stopped = track(state: AndroidPlayback.stopped, position: 0, updated: 101_000)
        #expect(read(&plan, track(), stopped, at: 1.5) == [], "the stopped reading cuts nothing")
        #expect(read(&plan, stopped, nil, at: 2) == [], "nor does the removal")
        // The session goes without a stopped reading in between.
        var direct = CushionPlan()
        #expect(direct.sent(.stop, at: 1) == [])
        #expect(read(&direct, track(), nil, at: 2) == [])
        // A session the guest stopped by itself has no sound to cut either.
        var own = CushionPlan()
        let ownStop = track(state: AndroidPlayback.stopped, position: 100_000, updated: 101_000)
        #expect(read(&own, track(), ownStop, at: 2) == [])
        #expect(read(&own, ownStop, nil, at: 3) == [])
        // A Stop is for its session: once that session answers it, or another
        // one comes, the loss of the other is an unrelated loss.
        var answered = CushionPlan()
        #expect(answered.sent(.stop, at: 1) == [])
        let stoppedA = track(state: AndroidPlayback.stopped, position: 0, updated: 101_000)
        #expect(read(&answered, track(), stoppedA, at: 1.5) == [])
        let other = track(position: 10_000, updated: 106_000, package: "com.example.other")
        #expect(read(&answered, stoppedA, other, at: 2) == [.flush])
        #expect(read(&answered, other, nil, at: 6) == [.flush], "B lost in the middle of its track")
        var again = CushionPlan()
        #expect(again.sent(.stop, at: 1) == [])
        #expect(read(&again, track(), stoppedA, at: 1.5) == [])
        let playsAgain = track(position: 1_000, updated: 103_000)
        #expect(read(&again, stoppedA, playsAgain, at: 3) == [])
        #expect(read(&again, playsAgain, nil, at: 5) == [.flush], "the answered Stop is spent")
        var replacedAtOnce = CushionPlan()
        #expect(replacedAtOnce.sent(.stop, at: 1) == [])
        #expect(read(&replacedAtOnce, track(), other, at: 2) == [.flush])
        #expect(read(&replacedAtOnce, other, nil, at: 6) == [.flush])
        // A Stop nobody answered is not remembered for ever.
        var stale = CushionPlan()
        #expect(stale.sent(.stop, at: 1) == [])
        #expect(read(&stale, track(), nil, at: 1 + CushionPlan.stopAnswerBound + 1) == [.flush])
        // A session that is lost with no Stop sent, and a replacement, still drop.
        var lost = CushionPlan()
        #expect(read(&lost, track(), nil, at: 2) == [.flush])
        var replaced = CushionPlan()
        #expect(replaced.sent(.stop, at: 1) == [])
        #expect(read(&replaced, track(), track(package: "com.example.other"), at: 2) == [.flush])
    }

    @Test func aStoppedReadingThatLostItsNamesFlushesNothing() {
        // A session that stops and clears its names: what it plays goes on to
        // nothing, no track changed.
        var plan = CushionPlan()
        let playing = track("One", position: 100_000)
        let stopped = track("", state: AndroidPlayback.stopped, position: 0, updated: 105_000)
        #expect(read(&plan, playing, stopped) == [])
    }

    @Test func aFreshPlayOfAnotherTrackAfterAStopFlushesNothing() {
        // What was stopped has no sound to cut: a Play after it starts afresh.
        var plan = CushionPlan()
        let stopped = track("One", state: AndroidPlayback.stopped, position: 0, updated: 105_000)
        let fresh = track("Two", position: 0, updated: 110_000, duration: 200_000)
        #expect(read(&plan, stopped, fresh) == [])
        // Also with the output held for a Pause that went out meanwhile: a
        // reading that stopped is no reading that paused.
        var held = CushionPlan()
        _ = held.sent(.pause, at: 1)
        #expect(read(&held, stopped, fresh) == [])
    }

    @Test func aSeekTheSessionReportsFlushesNothing() {
        var plan = CushionPlan()
        let before = track(position: 60_000, updated: 100_000)
        // Ten seconds on in real time: where it should be is 70 s; it says 150 s.
        // A position the guest reports never drops held or playing sound.
        let sought = track(position: 150_000, updated: 110_000)
        #expect(read(&plan, before, sought) == [])
        let later = track(position: 160_000, updated: 120_000)
        #expect(read(&plan, sought, later) == [])
        let drift = track(position: 171_000, updated: 130_000)
        #expect(read(&plan, later, drift) == [])
        // Nor does a jump back.
        let back = track(position: 20_000, updated: 140_000)
        #expect(read(&plan, drift, back) == [])
    }

    /// A reading of the media bridge: no Android clock, a frame token.
    private func frame(
        _ token: UInt32, position: Int64, state: Int = AndroidPlayback.playing, title: String = "Tone",
        duration: Int64 = 240_000
    ) -> MediaSession {
        musicSession(
            state: state, title: title, positionMs: position, updatedMs: 0, durationMs: duration, source: .bridge,
            frame: token)
    }

    @Test func aSeekOnTheMediaBridgeFlushesNothingAndNeitherDoesANewLengthOfTheTrack() {
        var plan = CushionPlan()
        let one = frame(1, position: 60_000)
        #expect(read(&plan, nil, one, at: 1) == [])
        // Two seconds on in the host's time the guest says 150 s: no reading
        // decides a flush.
        let sought = frame(2, position: 150_000)
        #expect(read(&plan, one, sought, at: 3) == [])
        // The track's length corrected, its position where it was going.
        let corrected = frame(3, position: 152_500, duration: 241_000)
        #expect(read(&plan, sought, corrected, at: 5) == [])
        // A reading of the frame the plan holds says nothing new.
        #expect(read(&plan, corrected, corrected, at: 9) == [])
        // From 167 s to 238 s in 15 s.
        let ending = frame(4, position: 238_000)
        #expect(read(&plan, corrected, ending, at: 20) == [])
        // A track that ended and went on to the next flushes nothing.
        let following = frame(5, position: 0, title: "Next", duration: 180_000)
        #expect(read(&plan, ending, following, at: 22) == [], "the last seconds of a track are heard")
    }

    @Test func aTrackOfNoKnownLengthChangesItsNamesWithTheSoundGoingOn() {
        // A radio or a live stream: its title changes, its position goes on,
        // and it states no length.
        var plan = CushionPlan()
        let one = frame(1, position: 600_000, title: "Song A", duration: 0)
        #expect(read(&plan, nil, one, at: 1) == [])
        let two = frame(2, position: 610_000, title: "Song B", duration: 0)
        #expect(read(&plan, one, two, at: 11) == [], "a new title alone is no skip")
        // Held, over a reading that still played, a change of names flushes
        // nothing: the track's own end, or a skip made while it played.
        var held = CushionPlan()
        #expect(read(&held, nil, one, at: 1) == [])
        _ = held.sent(.pause, at: 2)
        #expect(read(&held, one, two, at: 3) == [])
        // Over a reading that had said paused it flushes, whether or not the
        // track has a length: another track was picked.
        var picked = CushionPlan()
        let paused = frame(1, position: 600_000, state: AndroidPlayback.paused, title: "Song A", duration: 0)
        #expect(read(&picked, nil, one, at: 1) == [])
        _ = picked.sent(.pause, at: 2)
        #expect(read(&picked, one, paused, at: 2.2) == [])
        #expect(read(&picked, paused, frame(2, position: 0, state: AndroidPlayback.paused, title: "Song B", duration: 0), at: 5) == [.flush])
        var known = CushionPlan()
        let first = frame(1, position: 100_000, state: AndroidPlayback.paused, title: "Song A")
        #expect(read(&known, nil, frame(1, position: 99_000, title: "Song A"), at: 1) == [])
        _ = known.sent(.pause, at: 2)
        #expect(read(&known, frame(1, position: 99_000, title: "Song A"), first, at: 2.2) == [])
        #expect(read(&known, first, frame(2, position: 1_000, title: "Song B"), at: 3) == [.flush, .resume])
    }

    @Test func aTrackOfNoKnownLengthThatAdvancesOrJumpsFlushesNothing() {
        // Title A at 116 s, then title B at its start: the next track.
        var plan = CushionPlan()
        let one = frame(1, position: 116_000, title: "Song A", duration: 0)
        #expect(read(&plan, nil, one, at: 1) == [])
        let two = frame(2, position: 0, title: "Song B", duration: 0)
        #expect(read(&plan, one, two, at: 5) == [], "the next track is no seek of the last")
        // The same title jumping back, and a new title that starts somewhere
        // in the middle, are readings of a track of no known length: nothing
        // to decide a flush.
        var same = CushionPlan()
        #expect(read(&same, nil, one, at: 1) == [])
        #expect(read(&same, one, frame(2, position: 0, title: "Song A", duration: 0), at: 5) == [])
        var middle = CushionPlan()
        #expect(read(&middle, nil, one, at: 1) == [])
        #expect(read(&middle, one, frame(2, position: 30_000, title: "Song B", duration: 0), at: 5) == [])
    }

    @Test func aJumpWithinTheSameTrackFlushesNothingAlsoInItsLastSeconds() {
        var plan = CushionPlan()
        let one = frame(1, position: 116_000, duration: 120_000)
        #expect(read(&plan, nil, one, at: 1) == [])
        // A jump back to 30 s of the same track is a reading: it decides
        // nothing.
        let jumped = frame(2, position: 30_000, duration: 120_000)
        #expect(read(&plan, one, jumped, at: 3) == [])
    }

    @Test func aTrackThatRepeatsFlushesNothingAndNeitherDoesAnyJumpToItsStart() {
        // Repeat one at a depth of 3 s: a jump back to the start is the loop,
        // and the old sound plays out.
        var loop = CushionPlan()
        let tail = frame(1, position: 236_000)
        #expect(read(&loop, nil, tail, at: 1) == [])
        let again = frame(2, position: 0)
        #expect(read(&loop, tail, again, at: 3) == [], "the loop flushes nothing")
        // The same jump from the middle of the track is a reading too.
        var middle = CushionPlan()
        let half = frame(1, position: 100_000)
        #expect(read(&middle, nil, half, at: 1) == [])
        #expect(read(&middle, half, frame(2, position: 0), at: 3) == [])
        // A Previous the host sent from the tail flushes at once, the
        // operations' way; the reading that follows adds nothing.
        var previous = CushionPlan()
        #expect(read(&previous, nil, tail, at: 1) == [])
        #expect(previous.sent(.previous, at: 2) == [.flush])
        #expect(read(&previous, tail, again, at: 3) == [])
        // A track of no known length has no tail: its jump to the start too.
        var unknown = CushionPlan()
        let radio = frame(1, position: 236_000, duration: 0)
        #expect(read(&unknown, nil, radio, at: 1) == [])
        #expect(read(&unknown, radio, frame(2, position: 0, duration: 0), at: 3) == [])
    }

    /// A run on a phone (media on, a cushion of 6 s): the player moved its
    /// session to the next track while the cushion still held about 6 s of the
    /// old one. The media bridge states no Android clock, so the old reading
    /// counts on from where the host first saw it; the guest had read 6.3 s of
    /// the 240 s track ahead of the host's clock while the cushion filled.
    @Test func aPlayersAdvanceToTheNextTrackWhileTheCushionHoldsTheOldOneFlushesNothing() {
        var plan = CushionPlan()
        let depth = 6_000
        func track(_ token: UInt32, _ title: String, position: Int64) -> MediaSession {
            musicSession(
                state: AndroidPlayback.playing, title: title, positionMs: position, updatedMs: 0,
                durationMs: 240_000, source: .bridge, frame: token)
        }
        let old = track(1, "Track A", position: 0)
        #expect(plan.session(from: nil, to: old, depthMilliseconds: depth, at: 0) == [])
        let next = track(2, "Track B", position: 0)
        #expect(
            plan.session(from: old, to: next, depthMilliseconds: depth, at: 233.7) == [],
            "6.3 s of the old track are left by the host's clock, within the depth and its margin")
        // A switch over a reading that played flushes nothing, wherever it is
        // and held or not: no position is asked.
        var playing = CushionPlan()
        #expect(playing.session(from: nil, to: old, depthMilliseconds: depth, at: 0) == [])
        #expect(playing.session(from: old, to: next, depthMilliseconds: depth, at: 231.9) == [])
        for pause in [231.0, 232.1] {
            var held = CushionPlan()
            #expect(held.session(from: nil, to: old, depthMilliseconds: depth, at: 0) == [])
            _ = held.sent(.pause, at: pause)
            #expect(held.session(from: old, to: next, depthMilliseconds: depth, at: 233) == [], "a Pause at \(pause) s")
        }
    }

    @Test func aSeekWhilePausedFlushesNothingAndKeepsTheHold() {
        var plan = CushionPlan()
        let paused = track(state: AndroidPlayback.paused, position: 70_000, updated: 110_000)
        _ = read(&plan, track(), paused)
        let moved = track(state: AndroidPlayback.paused, position: 20_000, updated: 115_000)
        #expect(read(&plan, paused, moved) == [])
        #expect(plan.held)
    }

    // MARK: Around a Play and after a flush

    /// A guest's session as the media bridge states it (no Android clock, a
    /// frame token for each reading) read at the host's time, and the host's
    /// time of each flush the plan answered with.
    private struct Replay {
        var plan = CushionPlan()
        private(set) var flushes: [Double] = []
        private var previous: MediaSession?
        private var token: UInt32 = 0

        mutating func read(
            _ at: Double, _ position: Int64, state: Int = AndroidPlayback.playing, title: String = "A",
            duration: Int64 = 0, speed: Double = 1, package: String = "com.example.music"
        ) {
            token += 1
            let session = musicSession(
                package: package, state: state, title: title, positionMs: position, updatedMs: 0, speed: speed,
                durationMs: duration, source: .bridge, frame: token)
            record(plan.session(from: previous, to: session, depthMilliseconds: MediaCushionPlanTests.depth, at: at), at)
            previous = session
        }

        /// The reading the plan holds, read again: the same frame.
        mutating func reread(_ at: Double) {
            guard let previous else { return }
            record(plan.session(from: previous, to: previous, depthMilliseconds: MediaCushionPlanTests.depth, at: at), at)
        }

        /// A reading every `step` seconds from `from` up to `to`, the position
        /// going on from `position` at the speed.
        mutating func steady(
            _ from: Double, _ to: Double, _ position: Int64, step: Double = 1, title: String = "A",
            duration: Int64 = 0, speed: Double = 1
        ) {
            var at = from
            while at < to - 1e-9 {
                let moved = Int64(((at - from) * 1000 * speed).rounded())
                read(at, position + moved, title: title, duration: duration, speed: speed)
                at += step
            }
        }

        mutating func paused(_ at: Double, _ position: Int64, title: String = "A", duration: Int64 = 0) {
            read(at, position, state: AndroidPlayback.paused, title: title, duration: duration)
        }

        mutating func sent(_ op: AndroidMediaOp, at: Double) {
            record(plan.sent(op, at: at), at)
        }

        /// The session is gone; the reading the plan holds stays the one the
        /// next one is judged against only when `keeping` (what the machine
        /// does not do: the plan alone is asked here).
        mutating func gone(at: Double, keeping: Bool = false) {
            record(plan.session(from: previous, to: nil, depthMilliseconds: MediaCushionPlanTests.depth, at: at), at)
            if !keeping { previous = nil }
        }

        mutating func discard(at: Double) {
            record(plan.discard(), at)
        }

        mutating func runEnded(at: Double) {
            record(plan.runEnded(), at)
        }

        private mutating func record(_ commands: [CushionCommand], _ at: Double) {
            if commands.contains(.flush) { flushes.append(at) }
        }
    }

    /// The shape of a pause on the image the rule is for: the Pause at `pause`
    /// (the sound and the position stop at `position`), the paused reading
    /// `ack` s later, the Play at `play`, the head reading (`head` ms past the
    /// paused one) 0.2 s after it, and a reading every `step` s up to `after`
    /// s after the Play that is where the sound is.
    private func hold(
        _ r: inout Replay, pause: Double, position: Int64, play: Double, head: Int64 = 3_000, ack: Double = 0.2,
        step: Double = 5, after: Double = 30, title: String = "A", duration: Int64 = 0
    ) {
        r.sent(.pause, at: pause)
        r.paused(pause + ack, position, title: title, duration: duration)
        r.sent(.play, at: play)
        r.read(play + 0.2, position + head + 200, title: title, duration: duration)
        var at = play + 0.2 + step
        while at < play + after {
            r.read(at, position + Int64(((at - play) * 1000).rounded()), title: title, duration: duration)
            at += step
        }
    }

    // The head after a Play, and what a flush dropped (no reading decides a flush)

    /// The pause cycles recorded on the image that counts only the frames it
    /// wrote (the cushion on at 3 s, then off): the Pause at 0, the readings
    /// from then on at the host's time, the Play at `play`. A paused reading
    /// repeats its position while held: the long holds keep the first two and
    /// the last. The first reading after the Play is the playback head. An
    /// event-only player has no reading before its Pause; one a second before
    /// primes the plan.
    private struct Cycle {
        let name: String
        let play: Double
        /// Whether the plan of that image flushed at the head reading, so
        /// that the readings after it carry the sound that flush dropped.
        let flushedAtHead: Bool
        let readings: [(Double, Int64)]
    }

    private static let cycles: [Cycle] = [
        Cycle(name: "off rig 8 s", play: 8.19, flushedAtHead: false, readings: [
            (-8.81, 23_765), (-3.77, 28_757), (0.28, 32_767), (1.21, 32_981), (6.19, 32_981), (8.38, 32_981),
            (11.21, 35_797), (16.24, 40_831), (21.36, 45_866), (26.32, 50_858), (31.40, 55_893)]),
        Cycle(name: "off rig 30 s", play: 30.15, flushedAtHead: false, readings: [
            (-7.05, 50_858), (-1.96, 55_893), (0.22, 58_111), (3.01, 58_367), (28.01, 58_367), (30.36, 58_367),
            (33.04, 61_013), (38.03, 66_047), (43.09, 71_039), (48.11, 76_074), (53.15, 81_066)]),
        Cycle(name: "off rig 90 s", play: 90.15, flushedAtHead: false, readings: [
            (-7.20, 76_074), (-2.16, 81_066), (0.21, 83_455), (2.86, 83_711), (87.98, 83_711), (90.36, 83_711),
            (93.04, 86_271), (97.91, 91_263), (102.95, 96_298), (107.98, 101_290), (113.02, 106_325)]),
        Cycle(name: "off event-only 8 s", play: 8.15, flushedAtHead: false, readings: [
            (-1.00, 32_832), (0.13, 33_832), (8.33, 33_878)]),
        Cycle(name: "off event-only 30 s", play: 30.16, flushedAtHead: false, readings: [
            (-1.00, 58_148), (0.18, 59_148), (30.41, 59_222)]),
        Cycle(name: "off event-only 90 s", play: 90.16, flushedAtHead: false, readings: [
            (-1.00, 83_230), (0.25, 84_230), (90.43, 84_230)]),
        Cycle(name: "3 s rig 8 s", play: 8.18, flushedAtHead: true, readings: [
            (-8.62, 23_594), (-3.52, 28_586), (0.18, 32_255), (1.42, 32_256), (6.52, 32_256), (8.37, 35_455),
            (11.46, 38_314), (16.54, 43_348), (21.49, 48_340), (26.59, 53_375), (31.53, 58_367)]),
        Cycle(name: "3 s rig 30 s", play: 30.14, flushedAtHead: true, readings: [
            (-6.77, 53_375), (-1.83, 58_367), (0.18, 60_287), (3.27, 60_288), (28.30, 60_288), (30.31, 63_487),
            (33.24, 66_218), (38.33, 71_252), (43.26, 76_287), (48.36, 81_279), (53.30, 86_314)]),
        Cycle(name: "3 s rig 90 s", play: 90.14, flushedAtHead: true, readings: [
            (-6.94, 81_279), (-2.00, 86_314), (0.16, 88_319), (3.10, 88_320), (88.27, 88_320), (90.42, 91_520),
            (93.35, 94_251), (98.27, 99_286), (103.36, 104_319), (108.29, 109_312), (113.35, 114_346)]),
        Cycle(name: "3 s event-only 8 s", play: 8.17, flushedAtHead: true, readings: [
            (-1.00, 32_503), (0.27, 33_503), (8.42, 36_396)]),
        Cycle(name: "3 s event-only 30 s", play: 30.15, flushedAtHead: true, readings: [
            (-1.00, 60_525), (0.18, 61_525), (30.30, 64_470)]),
        Cycle(name: "3 s event-only 90 s", play: 90.15, flushedAtHead: true, readings: [
            (-1.00, 88_597), (0.20, 89_597), (90.39, 92_502), (114.57, 116_711)]),
    ]

    /// The flushes of a cycle's readings through the plan; with `deflushed`,
    /// the readings after the head moved back by the sound the flush at the
    /// head dropped (what they say when nothing is flushed there).
    private func flushes(of cycle: Cycle, deflushed: Bool) -> [Double] {
        var r = Replay()
        var pauseSent = false
        var playSent = false
        var pausedPosition: Int64 = 0
        var shift: Int64 = 0
        for (t, position) in cycle.readings {
            if t > 0, !pauseSent {
                r.sent(.pause, at: 100)
                pauseSent = true
            }
            if t > cycle.play, !playSent {
                r.sent(.play, at: 100 + cycle.play)
                playSent = true
                if deflushed, cycle.flushedAtHead {
                    shift = position - (pausedPosition + Int64(((t - cycle.play) * 1000).rounded()))
                    r.read(100 + t, position)
                    continue
                }
            }
            let paused = t > 0 && t < cycle.play
            if paused { pausedPosition = position }
            r.read(100 + t, position - shift, state: paused ? AndroidPlayback.paused : AndroidPlayback.playing)
        }
        return r.flushes
    }

    @Test func theRecordedPauseCyclesAreNoSeek() {
        for cycle in Self.cycles {
            #expect(flushes(of: cycle, deflushed: false) == [], "\(cycle.name) as recorded")
            if cycle.flushedAtHead {
                #expect(flushes(of: cycle, deflushed: true) == [], "\(cycle.name) with no flush at the head")
            }
        }
    }

    @Test func theHeadReadingAfterAPlayIsNoSeek() {
        // Three holds of 8, 30 and 90 s on a player that reads every 5 s.
        var r = Replay()
        r.steady(0, 20, 10_000, step: 5)
        hold(&r, pause: 20, position: 30_000, play: 28)
        hold(&r, pause: 60, position: 62_000, play: 90)
        hold(&r, pause: 130, position: 102_000, play: 220)
        #expect(r.flushes == [])
    }

    @Test func anEventOnlyPlayersHeadAndItsNextReadingAtThePauseAreNoSeek() {
        // Readings at the Pause and the Play only: the head 2.75 s past the
        // paused reading, then the next reading at the next Pause.
        var r = Replay()
        r.steady(0, 1, 10_000)
        r.sent(.pause, at: 10)
        r.paused(10.2, 19_000)
        r.sent(.play, at: 18)
        r.read(18.2, 21_750)
        r.sent(.pause, at: 43)
        r.paused(43.2, 43_900)
        r.sent(.play, at: 73)
        r.read(73.2, 46_650)
        r.sent(.pause, at: 98)
        r.paused(98.2, 68_800)
        #expect(r.flushes == [])
    }

    @Test func aCachedRereadOfTheHeadFrameDoesNotMakeItANewReading() {
        // The player's poll reads the head frame again every 10 s, and the
        // next fresh reading is at the next Pause.
        var events = Replay()
        events.steady(0, 1, 10_000)
        events.sent(.pause, at: 10)
        events.paused(10.2, 19_000)
        events.sent(.play, at: 18)
        events.read(18.25, 21_750)
        for at in [28.25, 38.25] { events.reread(at) }
        events.sent(.pause, at: 48)
        events.paused(48.25, 49_000)
        #expect(events.flushes == [])
        // The head at 63 s, read again at 20.25 and 30.25 s, and the Pause
        // where the sound is, at 80 s.
        var poll = Replay()
        poll.steady(0, 10, 50_000, step: 10)
        poll.sent(.pause, at: 10)
        poll.paused(10.2, 60_000)
        poll.sent(.play, at: 20)
        poll.read(20.25, 63_000)
        poll.reread(30.25)
        poll.sent(.pause, at: 40)
        poll.paused(40.25, 80_000)
        #expect(poll.flushes == [])
    }

    /// The guest counts sound it could not give the held output, and sound a
    /// flush dropped, as written: its next reading is ahead of where the old
    /// one was going, once, and then steady. A jump of its position and what
    /// follows it flush nothing.
    @Test func aJumpOfTheGuestsPositionAndWhatFollowsItFlushNothing() {
        var r = Replay()
        for k in 0..<4 { r.read(5.0 * Double(k), 10_000 + 5_000 * Int64(k)) }
        r.read(20, 90_000)
        r.read(25, 98_000)  // 5 s on, and 3 s more
        for k in 1..<6 { r.read(25 + 5.0 * Double(k), 98_000 + 5_000 * Int64(k)) }
        r.read(60, 200_000)
        #expect(r.flushes == [])
        // The same with a poll that reads the frame of the jump again, and
        // the correction arriving at 31 s.
        var poll = Replay()
        poll.steady(0, 20, 30_000, step: 10)
        poll.read(20, 90_000)
        poll.reread(30)
        poll.read(31, 104_000)
        poll.steady(36, 60, 109_000, step: 5)
        #expect(poll.flushes == [])
    }

    @Test func aPausedFrameThatComesLateIsJudgedAtTheMomentOfThePause() {
        var r = Replay()
        r.steady(0, 10, 50_000, step: 0.5)
        r.sent(.pause, at: 10)
        r.paused(12.25, 60_000)  // 2.25 s late, where the sound stopped
        r.sent(.play, at: 20)
        r.read(20.2, 63_200)
        r.steady(25.2, 40, 65_200, step: 5)
        #expect(r.flushes == [])
    }

    @Test func aPausedFrameAtNoPositionIsNoReading() {
        var r = Replay()
        r.steady(0, 10, 50_000, step: 0.5)
        r.sent(.pause, at: 10)
        r.paused(10.2, -1)
        r.sent(.play, at: 20)
        r.read(20.2, 63_000)
        r.read(24.2, 64_000)  // the head's 3 s corrected
        r.steady(29.2, 40, 69_000, step: 5)
        #expect(r.flushes == [])
    }

    @Test func aShortCueThatWrapsAroundAPauseIsNoSeek() {
        // A 4 s cue paused at 3.7 s, resumed, wrapping to 0 and its length
        // updated by a millisecond.
        var r = Replay()
        r.steady(0, 3.5, 0, step: 0.5, duration: 4_000)
        r.sent(.pause, at: 3.7)
        r.paused(3.8, 3_700, duration: 4_000)
        r.sent(.play, at: 8)
        r.read(8.2, 3_700, duration: 4_000)
        r.read(8.6, 0, duration: 4_000)
        r.read(10.3, 1_700, duration: 4_001)
        r.steady(11, 30, 2_400, duration: 4_001)
        #expect(r.flushes == [])
    }

    @Test func aRewindWhileHeldAndASeekAtThePlayFlushNothing() {
        var r = Replay()
        r.steady(0, 10, 50_000)
        r.sent(.pause, at: 10)
        r.paused(10.2, 60_000)
        r.paused(12, 55_000)  // 5 s back
        r.paused(13, 54_000)  // and 1 s more
        r.sent(.play, at: 41)
        r.read(41.2, 84_000)  // 30 s on at the Play
        r.steady(42.2, 60, 85_000)
        #expect(r.flushes == [])
    }

    @Test func aRewindAtThePlayReadingFlushesNothingWhateverItsSize() {
        for back: Int64 in [5_000, 2_000, 1_500, 1_000] {
            var r = Replay()
            r.steady(0, 10, 50_000, step: 5)
            r.sent(.pause, at: 10)
            r.paused(10.2, 60_000)
            r.sent(.play, at: 18)
            r.read(18.2, 60_000 - back)
            r.steady(23.2, 40, 60_000 - back + 5_000, step: 5)
            #expect(r.flushes == [], "\(back) ms back at the Play reading")
        }
    }

    @Test func aRewindWhileHeldFlushesNothing() {
        for back: Int64 in [5_000, 2_000] {
            var r = Replay()
            r.steady(0, 10, 50_000, step: 5)
            r.sent(.pause, at: 10)
            r.paused(10.2, 60_000)
            r.paused(12, 60_000 - back)
            r.sent(.play, at: 18)
            r.read(18.2, 60_000 - back + 3_200)
            r.steady(23.2, 40, 60_000 - back + 5_000, step: 5)
            #expect(r.flushes == [], "\(back) ms back while held")
        }
    }

    @Test func aGuestSeekAfterAPlayFlushesNothingWhateverItsSize() {
        // A forward seek of the guest's, 3 s and 15 s after a Play: the head
        // reading leads by the depth, so the first seconds play the old sound
        // up to the depth and nothing is lost.
        for (ahead, after) in [(Int64(3_000), 3.0), (5_000, 3), (60_000, 3), (3_000, 15), (5_000, 15), (60_000, 15)] {
            var r = Replay()
            r.steady(0, 10, 50_000, step: 5)
            hold(&r, pause: 10, position: 60_000, play: 18, after: after - 0.5)
            r.read(18 + after, 60_000 + Int64(after * 1000) + ahead)
            r.steady(23 + after, 45 + after, 65_000 + Int64(after * 1000) + ahead, step: 5)
            #expect(r.flushes == [], "\(ahead) ms ahead, \(after) s after a Play")
        }
    }

    @Test func aGuestSeekFarAfterAPlayOrALongHoldFlushesNothing() {
        // The first frame of an event-only player 30 s after its Play.
        var late = Replay()
        late.steady(0, 1, 10_000)
        late.sent(.pause, at: 10)
        late.paused(10.2, 19_000)
        late.sent(.play, at: 18)
        late.read(48, 19_000 + 30_000 + 3_500)
        #expect(late.flushes == [])
        // A seek long after a Play on a player that reads every second.
        var played = Replay()
        played.steady(0, 10, 50_000)
        hold(&played, pause: 10, position: 60_000, play: 18, after: 0)
        played.steady(19.2, 60, 61_200)
        played.read(60.2, 104_700)
        #expect(played.flushes == [])
    }

    @Test func aDoublePressAndAPauseRightAfterAPlayAreNoSeek() {
        // The Pause and the Play half a second apart with no paused frame,
        // the head at the first Play.
        var press = Replay()
        press.steady(0, 10, 50_000)
        press.sent(.pause, at: 10)
        press.paused(10.2, 60_000)
        press.sent(.play, at: 15)
        press.read(15.2, 63_200)
        press.steady(16.2, 21.2, 61_200)
        press.sent(.pause, at: 21.3)
        press.sent(.play, at: 21.8)
        press.read(22, 66_800)
        press.steady(27, 40, 71_800, step: 5)
        #expect(press.flushes == [])
        // A Pause a second after the Play: the head, then the paused frame
        // where the sound is.
        var after = Replay()
        after.steady(0, 10, 50_000)
        after.sent(.pause, at: 10)
        after.paused(10.2, 60_000)
        after.sent(.play, at: 18)
        after.read(18.2, 63_200)
        after.sent(.pause, at: 19)
        after.paused(19.2, 61_000)
        after.sent(.play, at: 25)
        after.read(25.2, 64_200)
        after.steady(30.2, 45, 66_200, step: 5)
        #expect(after.flushes == [])
    }

    @Test func aRebufferAfterAPlayStandsStill() {
        // Six seconds of buffering or connecting at the paused position, read
        // at its start and its end, and read each second.
        for state in [AndroidPlayback.buffering, AndroidPlayback.connecting] {
            var ends = Replay()
            ends.steady(0, 10, 50_000)
            ends.sent(.pause, at: 10)
            ends.paused(10.2, 60_000)
            ends.sent(.play, at: 18)
            ends.read(18.2, 60_000, state: state)
            ends.read(24.2, 60_000)
            ends.steady(25.2, 40, 61_000)
            #expect(ends.flushes == [], "state \(state), read at its start and end")
            var each = Replay()
            each.steady(0, 10, 50_000)
            each.sent(.pause, at: 10)
            each.paused(10.2, 60_000)
            each.sent(.play, at: 18)
            for k in 0..<6 { each.read(18.2 + Double(k), 60_000, state: state) }
            each.steady(24.2, 40, 60_000)
            #expect(each.flushes == [], "state \(state), read each second")
        }
    }

    @Test func aRateOtherThanOneAfterAHoldIsNoSeek() {
        for rate in [0.5, 2.0] {
            var r = Replay()
            r.steady(0, 10, 50_000, step: 5)
            r.sent(.pause, at: 10)
            r.paused(10.2, 60_000)
            r.sent(.play, at: 18)
            r.read(18.2, 63_100, speed: rate)
            r.steady(23.2, 60, 60_000 + Int64(5_000 * rate), step: 5, speed: rate)
            #expect(r.flushes == [], "\(rate)x")
        }
    }

    @Test func aShortCueOnRepeatOneIsNoSeek() {
        for cue: Int64 in [4_000, 5_000] {
            var r = Replay()
            for k in 0..<30 {
                for j in 0..<Int(cue / 1_000) {
                    r.read(Double(k) * Double(cue) / 1_000 + Double(j), Int64(j) * 1_000, duration: cue)
                }
            }
            #expect(r.flushes == [], "a cue of \(cue) ms")
        }
    }

    @Test func anABLoopFlushesNothingAtAnyLoopNorDoesAScrubAmongThem() {
        // A 5 s cue that loops to 2 s: the cost is up to the depth of the old
        // sound that plays before each loop.
        var r = Replay()
        r.read(0, 2_000, duration: 5_000)
        for k in 1...120 { r.read(5.0 * Double(k), 2_000, duration: 5_000) }
        r.read(600.5, 4_950, duration: 5_000)
        #expect(r.flushes == [])
    }

    @Test func aGuestSeekFlushesNothingWhateverTheSpacingOfTheReadings() {
        for step in [0.5, 1, 2, 5, 10] {
            var r = Replay()
            r.steady(0, 60, 10_000, step: step)
            r.read(60 + step, 10_000 + 60_000 + Int64(step * 1_000) + 2_500)
            r.steady(60 + 2 * step, 90, 10_000 + 60_000 + Int64(2 * step * 1_000) + 2_500, step: step)
            #expect(r.flushes == [], "readings \(step) s apart")
        }
    }

    @Test func aGuestSeekBehindTheScreenFlushesNothingForwardOrBack() {
        // 60 s on and 40 s back in a track of ten minutes, read every 5 s.
        for jump: Int64 in [60_000, -40_000] {
            var r = Replay()
            r.steady(0, 60, 100_000, step: 5, duration: 600_000)
            r.read(60, 160_000 + jump, duration: 600_000)
            r.steady(65, 100, 165_000 + jump, step: 5, duration: 600_000)
            #expect(r.flushes == [], "\(jump) ms")
        }
    }

    @Test func aCachedRereadBetweenFreshReadingsChangesNothing() {
        var r = Replay()
        for k in 0..<12 {
            r.read(10.0 * Double(k), 10_000 + 10_000 * Int64(k))
            r.reread(10.0 * Double(k) + 5)
        }
        #expect(r.flushes == [])
    }

    // What flushes at once, and what a jump of the position leaves alone

    /// A jump of the guest's position: no reading turns it into a flush.
    private func afterAJump(duration: Int64 = 0) -> Replay {
        var r = Replay()
        r.steady(0, 10, 50_000, duration: duration)
        r.read(10, 90_000, duration: duration)
        return r
    }

    @Test func aSkipOrSeekTheHostSendsFlushesAtOnceEachTime() {
        for op: AndroidMediaOp in [.next, .previous, .fastForward, .rewind, .seek(positionMs: 120_000)] {
            var jumped = afterAJump()
            jumped.sent(op, at: 12)
            jumped.read(13, 96_000)
            #expect(jumped.flushes == [12], "\(op) after a jump")
            var played = Replay()
            played.steady(0, 10, 50_000)
            hold(&played, pause: 10, position: 60_000, play: 18, after: 0)
            played.sent(op, at: 20)
            played.read(21, 69_000)
            #expect(played.flushes == [20], "\(op) after a Play")
            var twice = Replay()
            twice.sent(op, at: 1)
            twice.sent(op, at: 2)
            #expect(twice.flushes == [1, 2], "\(op) twice")
        }
    }

    @Test func aTrackPickedAfterThePauseWasAnsweredFlushesAtOnce() {
        var r = afterAJump(duration: 200_000)
        r.sent(.pause, at: 11)
        r.paused(11.2, 91_000, duration: 200_000)
        r.read(12, 30_000, title: "B", duration: 200_000)
        r.read(13, 34_000, title: "B", duration: 200_000)
        #expect(r.flushes == [12])
    }

    @Test func aChangeOfNamesWhilePlayingFlushesNothingWhateverTheTrackAndItsPosition() {
        // A chapter of a long file: the next chapter's title, minutes in.
        var chapter = CushionPlan()
        let one = track("Chapter 1", position: 1_800_000, duration: 7_200_000)
        let two = track("Chapter 2", position: 1_801_000, updated: 101_000, duration: 7_200_000)
        #expect(read(&chapter, one, two) == [])
        // A crossfade that starts 10 s before the end of the track.
        var crossfade = CushionPlan()
        let ending = track("Song A", position: 230_000, duration: 240_000)
        let fading = track("Song B", position: 0, updated: 100_500, duration: 200_000)
        #expect(read(&crossfade, ending, fading) == [])
        // An ad break in the middle of a track, and the track again after it.
        var ad = CushionPlan()
        let song = track("Song A", position: 60_000)
        let spot = track("Ad", position: 0, updated: 101_000, duration: 30_000)
        #expect(read(&ad, song, spot) == [])
        #expect(read(&ad, spot, track("Song A", position: 60_000, updated: 131_000)) == [])
        // The same on the media bridge, which states no Android clock.
        var r = afterAJump(duration: 200_000)
        r.read(12, 30_000, title: "B", duration: 200_000)
        r.read(13, 34_000, title: "B", duration: 200_000)
        #expect(r.flushes == [])
    }

    @Test func aSkipInTheGuestsOwnControlsWhilePlayingFlushesNothingTheAcceptedCost() {
        // Soon after a Play, with the cushion still draining: the old sound
        // plays first, up to the depth, and the plan sends nothing.
        var r = Replay()
        r.steady(0, 10, 50_000, duration: 200_000)
        hold(&r, pause: 10, position: 60_000, play: 18, after: 0, duration: 200_000)
        r.read(21, 3_000, title: "B", duration: 180_000)
        r.read(22, 4_000, title: "B", duration: 180_000)
        #expect(r.flushes == [])
    }

    @Test func aTrackPickedOverAPausedReadingFlushesOnceAndThePlayResumesWithNothingOld() {
        // The Pause was answered: the guest's reading says paused. Another
        // track, paused or playing, was picked; the Play follows.
        for state in [AndroidPlayback.paused, AndroidPlayback.playing] {
            var plan = CushionPlan()
            let old = track("One", position: 100_000)
            #expect(read(&plan, nil, old) == [])
            #expect(plan.sent(.pause, at: 1) == [.hold])
            let answered = track("One", state: AndroidPlayback.paused, position: 100_000, updated: 101_000)
            #expect(read(&plan, old, answered) == [])
            let picked = track("Two", state: state, position: 0, updated: 105_000, duration: 200_000)
            if state == AndroidPlayback.paused {
                #expect(read(&plan, answered, picked) == [.flush], "a paused reading")
                #expect(plan.sent(.play, at: 20) == [.resume], "the Play flushes nothing more")
            } else {
                #expect(read(&plan, answered, picked) == [.flush, .resume], "a reading that plays")
                #expect(plan.sent(.play, at: 20) == [])
            }
            #expect(read(&plan, picked, track("Two", position: 3_000, updated: 108_000, duration: 200_000)) == [])
        }
        // Held by the guest's own pause: the track it picks plays at once.
        var own = CushionPlan()
        let old = track("One", position: 100_000)
        let paused = track("One", state: AndroidPlayback.paused, position: 100_000, updated: 101_000)
        #expect(read(&own, old, paused) == [.hold])
        let picked = track("Two", position: 0, updated: 110_000, duration: 200_000)
        #expect(read(&own, paused, picked) == [.flush, .resume])
        // The reading that stops after a paused one: the held sound goes once.
        var stopped = CushionPlan()
        #expect(read(&stopped, old, paused) == [.hold])
        #expect(read(&stopped, paused, track("", state: AndroidPlayback.stopped, position: 0, updated: 110_000)) == [.flush, .resume])
        // The host's Next while held flushes in `sent`, as before.
        var next = CushionPlan()
        #expect(next.sent(.pause, at: 1) == [.hold])
        #expect(next.sent(.next, at: 2) == [.flush])
    }

    @Test func aTrackPickedOverAPausedReadingAfterThePlayFlushesNothing() {
        // The Play went out and the output plays: nothing old is held, and
        // the paused reading the guest has not yet replaced is stale.
        var plan = CushionPlan()
        let old = track("One", position: 100_000)
        #expect(read(&plan, nil, old) == [])
        #expect(plan.sent(.pause, at: 1) == [.hold])
        let answered = track("One", state: AndroidPlayback.paused, position: 100_000, updated: 101_000)
        #expect(read(&plan, old, answered) == [])
        #expect(plan.sent(.play, at: 2) == [.resume])
        let picked = track("Two", position: 0, updated: 105_000, duration: 200_000)
        #expect(read(&plan, answered, picked) == [])
        // A paused reading of another track picked after the Play, too.
        var paused = CushionPlan()
        _ = paused.sent(.pause, at: 1)
        _ = paused.sent(.play, at: 2)
        #expect(read(&paused, answered, track("Two", state: AndroidPlayback.paused, position: 0, updated: 105_000)) == [])
    }

    @Test func anyNameThatChangesOverAPausedReadingIsAPickAndANewLengthIsNot() {
        func reading(
            _ title: String = "One", artist: String = "Probe", album: String = "Album", duration: Int64 = 240_000
        ) -> MediaSession {
            musicSession(
                state: AndroidPlayback.paused, title: title, artist: artist, album: album, positionMs: 100_000,
                updatedMs: 101_000, durationMs: duration, source: .bridge)
        }
        let cases: [(String, MediaSession, [CushionCommand])] = [
            ("the title", reading("Two"), [.flush]),
            ("the artist", reading(artist: "Other"), [.flush]),
            ("the album", reading(album: "Other"), [.flush]),
            ("the length alone", reading(duration: 241_000), []),
            ("nothing", reading(), []),
        ]
        for (what, next, expected) in cases {
            var plan = CushionPlan()
            _ = plan.sent(.pause, at: 1)
            #expect(read(&plan, track(), reading()) == [])
            #expect(read(&plan, reading(), next) == expected, "\(what) changes")
        }
    }

    @Test func aNaturalAdvanceThatRacesThePauseFlushesNothingInEitherOrder() {
        // Track A of 240 s advances to B at 233.70 s; the cushion is 6 s; A's
        // last frame (231.88 s into it, its length corrected late) reaches the
        // plan at 233.68 s. The Pause goes out just after the advance (233.75
        // s) or just before it (233.6 s); B's notice is paused or playing.
        let depth = 6_000
        for pauseFirst in [false, true] {
            for state in [AndroidPlayback.paused, AndroidPlayback.playing] {
                var plan = CushionPlan()
                let label = "the Pause \(pauseFirst ? "before" : "after") the frame, B \(state)"
                #expect(plan.session(from: nil, to: frame(1, position: 0, title: "A", duration: 0), depthMilliseconds: depth, at: 0) == [])
                if pauseFirst { #expect(plan.sent(.pause, at: 233.6) == [.hold], "\(label)") }
                let last = frame(2, position: 231_880, title: "A")
                #expect(plan.session(from: frame(1, position: 0, title: "A", duration: 0), to: last, depthMilliseconds: depth, at: 233.68) == [], "\(label)")
                if !pauseFirst { #expect(plan.sent(.pause, at: 233.75) == [.hold], "\(label)") }
                let next = frame(3, position: 0, state: state, title: "B", duration: 200_000)
                #expect(plan.session(from: last, to: next, depthMilliseconds: depth, at: 233.9) == [], "B's notice, \(label)")
                // What follows says paused, and the Play resumes the held tail.
                let held = frame(4, position: 0, state: AndroidPlayback.paused, title: "B", duration: 200_000)
                #expect(plan.session(from: next, to: held, depthMilliseconds: depth, at: 234.2) == [], "\(label)")
                #expect(plan.sent(.play, at: 260) == [.resume], "\(label)")
            }
        }
    }

    @Test func anotherApplicationsSessionFlushesAtOnce() {
        var r = afterAJump()
        r.read(12, 10_000, package: "com.example.other")
        r.read(13, 14_000, package: "com.example.other")
        #expect(r.flushes == [12])
    }

    @Test func aSessionThatIsGoneInTheMiddleOfATrackFlushesAtOnce() {
        var r = afterAJump(duration: 200_000)
        r.gone(at: 12, keeping: true)
        r.read(13, 96_000, duration: 200_000)
        #expect(r.flushes == [12])
    }

    @Test func aDiscardFlushesWhatIsHeldAndOnlyThat() {
        var unheld = afterAJump()
        unheld.discard(at: 12)
        unheld.read(13, 96_000)
        #expect(unheld.flushes == [])
        var held = afterAJump()
        held.sent(.pause, at: 11)
        held.paused(11.2, 91_000)
        held.discard(at: 12)
        held.read(13, 94_000)
        #expect(held.flushes == [12])
    }

    @Test func aStopFlushesWhatIsHeldAndPlaysOutWhatIsNot() {
        var playing = afterAJump()
        playing.sent(.stop, at: 12)
        playing.read(13, 96_000)
        #expect(playing.flushes == [])
        var held = afterAJump()
        held.sent(.pause, at: 11)
        held.paused(11.2, 91_000)
        held.sent(.stop, at: 12)
        #expect(held.flushes == [12])
    }

    @Test func theEndOfTheRunFlushesWhatIsHeldAndOnlyThat() {
        var unheld = afterAJump()
        unheld.runEnded(at: 12)
        unheld.read(13, 96_000)
        #expect(unheld.flushes == [])
        var held = afterAJump()
        held.sent(.pause, at: 11)
        held.paused(11.2, 91_000)
        held.runEnded(at: 12)
        #expect(held.flushes == [12])
    }

    // The shapes the guest's readings take around a hold

    /// The paused session creeps toward the paused head while the output
    /// holds, the Play reads that head (3 s ahead of the sound), and the
    /// readings after it stay there until the sound is heard.
    @Test func aPausedSessionThatCreepsToItsHeadAndReadsItAtThePlayIsNoSeek() {
        var r = Replay()
        r.steady(0, 30, 27_000)
        r.sent(.pause, at: 30)
        r.paused(30.3, 57_000)
        for k in 1..<8 { r.paused(30.3 + Double(k), 57_000 + 200 * Int64(k)) }
        r.sent(.play, at: 38)
        r.read(38.2, 60_000)
        for k in 0..<3 { r.read(39.2 + Double(k), 60_000) }
        r.steady(42.2, 60, 61_200)
        #expect(r.flushes == [])
    }

    @Test func aTrackThatAdvancesRightAfterAPlayIsNoSeekWhenItsLengthComesLate() {
        // Pause at 118 s of 120, the Play, the advance to the next track two
        // seconds on, and that track's length one reading later.
        var r = Replay()
        r.steady(0, 10, 108_000, duration: 120_000)
        r.sent(.pause, at: 10)
        r.paused(10.2, 118_200, duration: 120_000)
        r.sent(.play, at: 15)
        r.read(15.2, 118_200, duration: 120_000)
        r.read(17.2, 0, title: "B")
        r.read(18.2, 1_000, title: "B", duration: 200_000)
        r.steady(19.2, 40, 2_000, title: "B", duration: 200_000)
        #expect(r.flushes == [])
    }

    @Test func aTrackThatRepeatsRightAfterAPlayIsNoSeek() {
        var r = Replay()
        r.steady(0, 10, 108_000, duration: 120_000)
        r.sent(.pause, at: 10)
        r.paused(10.2, 118_200, duration: 120_000)
        r.sent(.play, at: 15)
        r.read(15.2, 118_200, duration: 120_000)
        r.read(17.2, 0, duration: 120_000)
        r.steady(18.2, 40, 1_000, duration: 120_000)
        #expect(r.flushes == [])
    }

    @Test func aStopThenAFreshPlayRightAfterAPlayIsNoSeek() {
        var r = Replay()
        r.steady(0, 10, 50_000)
        r.sent(.pause, at: 10)
        r.paused(10.2, 60_200)
        r.sent(.play, at: 15)
        r.read(15.2, 60_200)
        r.read(16.2, 61_200)
        r.read(17, 0, state: AndroidPlayback.stopped)
        r.read(18, 0)
        r.steady(19, 40, 1_000)
        #expect(r.flushes == [])
    }

    @Test func aPauseAndAPlayHalfASecondApartAreNoSeek() {
        var r = Replay()
        r.steady(0, 10, 50_000)
        r.sent(.pause, at: 10)
        r.paused(10.2, 60_000)
        r.sent(.play, at: 15)
        r.steady(15.2, 21.2, 60_000)
        r.sent(.pause, at: 21.3)
        r.sent(.play, at: 21.8)
        r.steady(22.2, 40, 67_000)
        #expect(r.flushes == [])
    }

    @Test func aSecondHoldWhoseGuestReportsItsHeadAheadIsNoSeek() {
        // The second paused reading is 3 s ahead of the sound, and the next
        // one after the Play is where the sound is.
        var r = Replay()
        r.steady(0, 10, 50_000)
        r.sent(.pause, at: 10)
        r.paused(10.2, 60_000)
        r.sent(.play, at: 15)
        r.steady(15.2, 21.2, 60_000)
        r.sent(.pause, at: 21.3)
        r.paused(21.5, 69_000)
        r.sent(.play, at: 22.3)
        r.read(22.5, 69_000)
        r.steady(25.5, 45, 69_200)
        #expect(r.flushes == [])
    }

    @Test func aRateChangeAfterTheResumeIsNoSeek() {
        // Four seconds at 1x, then 2x.
        var r = Replay()
        r.steady(0, 10, 50_000)
        r.sent(.pause, at: 10)
        r.paused(10.2, 60_000)
        r.sent(.play, at: 15)
        r.steady(15.2, 19.2, 60_000)
        r.read(19.2, 64_000, speed: 2)
        r.steady(20.2, 30, 66_000, speed: 2)
        #expect(r.flushes == [])
    }

    @Test func aBufferingAfterTheResumeIsNoSeek() {
        // Six seconds of buffering at the paused position, then it plays.
        var r = Replay()
        r.steady(0, 10, 50_000)
        r.sent(.pause, at: 10)
        r.paused(10.2, 60_000)
        r.sent(.play, at: 15)
        for k in 0..<6 { r.read(15.2 + Double(k), 60_000, state: AndroidPlayback.buffering) }
        r.steady(21.2, 40, 60_000)
        #expect(r.flushes == [])
    }

    // The readings that stand around a hold the plan has no clock for

    @Test func aSessionThatPausedItselfAndPlaysAgainResumesWithNoFlush() {
        // An unattended call or route interruption: the session pauses at 60 s
        // and its first playing reading is the head, 3 s on, with no Play sent.
        var r = Replay()
        r.steady(0, 10, 50_000)
        r.paused(10.2, 60_000)
        #expect(r.plan.held)
        r.read(18.2, 63_200)
        #expect(!r.plan.held)
        r.steady(23.2, 40, 65_200, step: 5)
        #expect(r.flushes == [])
        // The same where the first playing reading is far from the paused one.
        var far = Replay()
        far.steady(0, 10, 50_000)
        far.paused(10.2, 60_000)
        far.read(18.2, 120_000)
        #expect(!far.plan.held)
        #expect(far.flushes == [])
    }

    @Test func aStillPlayingFrameBetweenThePauseAndItsAnswerFlushesNothing() {
        // The Pause at 60 s at t=1, a fresh metadata frame that still plays at
        // 1.25 s reading 60 s, and the paused acknowledgement at 3.5 s saying
        // 60 s as well.
        var r = Replay()
        r.steady(0, 1, 59_000)
        r.sent(.pause, at: 1)
        r.read(1.25, 60_000)
        r.paused(3.5, 60_000)
        r.sent(.play, at: 8)
        r.read(8.2, 63_200)
        r.steady(13.2, 30, 65_200, step: 5)
        #expect(r.flushes == [])
    }

    @Test func aSecondHoldBeforeAnyPausedFrameLeavesTheEarlierHeadAlone() {
        // The Play at 10, the head at 63.2 s, then a Pause and a Play half a
        // second apart with no paused frame, and the same head again.
        var r = Replay()
        r.steady(0, 5, 55_000)
        r.sent(.pause, at: 5)
        r.paused(5.2, 60_000)
        r.sent(.play, at: 10)
        r.read(10.25, 63_200)
        r.sent(.pause, at: 12)
        r.sent(.play, at: 12.5)
        r.read(12.75, 63_200)
        r.steady(17.75, 40, 66_200, step: 5)
        #expect(r.flushes == [])
        // A second hold acknowledged at 66 s, and a guest rewind of 3 s 44 s
        // later.
        var again = Replay()
        again.steady(0, 5, 55_000)
        again.sent(.pause, at: 5)
        again.paused(5.2, 60_000)
        again.sent(.play, at: 10)
        again.read(10.25, 63_200)
        again.sent(.pause, at: 12)
        again.paused(12.2, 66_000)
        again.sent(.play, at: 14)
        again.read(14.2, 66_000)
        again.steady(19.2, 58, 70_000, step: 5)
        again.read(58.2, 107_000)
        #expect(again.flushes == [])
    }

    @Test func twoPlayingFramesDeliveredAsOneNoticeFlushNothing() {
        // The Play from 60 s, the head frame (63.2 s) and the honest progress
        // that follows it coalesced into the one reading the plan sees, 5.25 s
        // after the Play at 1x and 2.85 s after it at 2x.
        for (speed, after, position) in [(1.0, 5.25, Int64(64_840)), (2.0, 2.85, 64_880)] {
            var r = Replay()
            r.steady(0, 5, 55_000)
            r.sent(.pause, at: 5)
            r.paused(5.2, 60_000)
            r.sent(.play, at: 10)
            r.read(10 + after, position, speed: speed)
            r.steady(10 + after + 5, 40, position + Int64(5_000 * speed), step: 5, speed: speed)
            #expect(r.flushes == [], "\(speed)x")
        }
    }

    @Test func aSeekTheHostSentFlushesOnceAndItsConfirmationNothing() {
        var r = Replay()
        hold(&r, pause: 10, position: 60_200, play: 18, head: 0, after: 0)
        r.sent(.seek(positionMs: 120_000), at: 20)
        r.read(21, 120_000)
        r.steady(22, 40, 121_000)
        #expect(r.flushes == [20])
        // A cached paused frame between a seek of a held cushion and its
        // confirmation.
        var held = Replay()
        held.steady(0, 10, 50_000)
        held.sent(.pause, at: 10)
        held.paused(10.2, 60_000)
        held.sent(.seek(positionMs: 120_000), at: 12)
        held.reread(13)
        held.paused(14, 120_000)
        #expect(held.flushes == [12])
    }

    @Test func aDiscardOfWhatIsNotHeldThenAGuestSeekFlushNothing() {
        // The mode that passes no media through, and a guest seek.
        var r = Replay()
        r.steady(0, 1, 10_000)
        r.read(1, 40_000)
        r.read(2, 41_000)
        r.discard(at: 3)
        r.steady(4, 7, 43_000)
        r.read(7, 90_000)
        r.steady(8, 12, 91_000)
        #expect(r.flushes == [])
    }

    @Test func aSkipTheHostSendsFlushesOnceAndItsMidTrackConfirmationFlushesNothing() {
        var r = Replay()
        r.steady(0, 1, 10_000)
        r.read(1, 40_000, duration: 200_000)
        r.steady(2, 4, 41_000, duration: 200_000)
        r.sent(.next, at: 4)
        r.read(5, 30_000, title: "B", duration: 200_000)
        r.steady(6, 10, 31_000, title: "B", duration: 200_000)
        #expect(r.flushes == [4])
    }

    /// A track of 120 s read at 113 s, the host's `op` at 1 s, the Pause at
    /// `pause`, and the reading of the next track reaching the plan at
    /// `notice`, paused or (while the Pause awaits its answer) still playing
    /// (the notice of the guest coalesces what it said). With `frame`, a
    /// frame of the old track that still plays, read after the Pause, comes
    /// first at the time and position given.
    private func skipThenPause(
        _ op: AndroidMediaOp, pause: Double, notice: Double, state: Int = AndroidPlayback.paused,
        frame: (at: Double, position: Int64)? = nil
    ) -> [Double] {
        var r = Replay()
        r.read(1, 113_000, title: "A", duration: 120_000)
        r.sent(op, at: 1)
        r.sent(.pause, at: pause)
        if let frame { r.read(frame.at, frame.position, title: "A", duration: 120_000) }
        r.read(notice, state == AndroidPlayback.paused ? 0 : 100, state: state, title: "B", duration: 200_000)
        return r.flushes
    }

    @Test func aSkipThenAPauseThenALateNoticeOfTheNextTrackFlushesNothingMore() {
        // The host's skip flushed at once (the 1). The notice of the next
        // track is a reading over one that played, however late it comes, and
        // flushes nothing more.
        for op: AndroidMediaOp in [.next, .previous] {
            #expect(skipThenPause(op, pause: 2, notice: 4) == [1], "\(op), the notice 2 s after the Pause")
            #expect(skipThenPause(op, pause: 2.9, notice: 3.2) == [1], "\(op), the Pause 5.1 s from the end")
            #expect(skipThenPause(op, pause: 2, notice: 60) == [1], "\(op), the notice a minute later")
            // The notice still playing, while the Pause awaits its answer.
            #expect(
                skipThenPause(op, pause: 2, notice: 4, state: AndroidPlayback.playing) == [1],
                "\(op), a playing notice")
            #expect(
                skipThenPause(op, pause: 2.9, notice: 3.2, state: AndroidPlayback.playing) == [1],
                "\(op), a playing notice 5.1 s from the end")
            // A frame of the old track read after the Pause comes first.
            #expect(
                skipThenPause(op, pause: 2, notice: 4, frame: (2.25, 114_500)) == [1],
                "\(op), a frame of the old track after the Pause")
            #expect(
                skipThenPause(op, pause: 2.9, notice: 3.4, frame: (3.05, 115_050)) == [1],
                "\(op), a frame read 150 ms after a Pause 5.1 s from the end")
        }
        // A skip made in the guest's own controls with no command of the host,
        // and a Pause: the notice of the next track flushes nothing, whatever
        // the position of the old one (the accepted cost of the rule).
        var guest = Replay()
        guest.read(0, 113_999, title: "A", duration: 120_000)
        guest.sent(.pause, at: 1)
        guest.read(5, 0, state: AndroidPlayback.paused, title: "B", duration: 180_000)
        #expect(guest.flushes == [])
    }

    @Test func aTrackThatEndedBeforeTheHoldAndALateNoticeOfTheNextOneFlushNothing() {
        // No skip: the Pause 2 s before the end of the track, then the next
        // track's paused notice, late. Its last seconds were the sound held.
        var r = Replay()
        r.read(0, 117_000, title: "A", duration: 120_000)
        r.sent(.pause, at: 1)
        r.read(5, 0, state: AndroidPlayback.paused, title: "B", duration: 180_000)
        #expect(r.flushes == [])
        // At the edge of the end's margin (the depth and 2 s): the Pause with
        // 5 s left.
        var edge = Replay()
        edge.read(0, 114_000, title: "A", duration: 120_000)
        edge.sent(.pause, at: 1)
        edge.read(5, 0, state: AndroidPlayback.paused, title: "B", duration: 180_000)
        #expect(edge.flushes == [])
        // The notice still playing, while the Pause awaits its answer: the
        // sound stopped at the Pause, 1 s before the end.
        var playing = Replay()
        playing.read(0, 118_000, title: "A", duration: 120_000)
        playing.sent(.pause, at: 1)
        playing.read(3, 100, title: "B", duration: 180_000)
        #expect(playing.flushes == [])
        // A frame of the old track read after the Pause, as late as 4 s.
        var late = Replay()
        late.read(0, 117_000, title: "A", duration: 120_000)
        late.sent(.pause, at: 1)
        late.read(1.25, 118_250, title: "A", duration: 120_000)
        late.read(4, 0, state: AndroidPlayback.paused, title: "B", duration: 180_000)
        #expect(late.flushes == [])
        // A hold that ended before the track did: the sound played on to its
        // end, and the notice of the next track is no skip.
        var resumed = Replay()
        resumed.read(0, 110_000, title: "A", duration: 120_000)
        resumed.sent(.pause, at: 1)
        resumed.sent(.play, at: 2)
        resumed.read(10, 0, state: AndroidPlayback.paused, title: "B", duration: 180_000)
        #expect(resumed.flushes == [])
    }

    @Test func aTrackPickedOverAPausedReadingFlushesButTheTracksOwnEndDoesNot() {
        // The person paused, the guest said so, then picked another track in
        // its own controls.
        var picked = CushionPlan()
        _ = picked.sent(.pause, at: 1)
        let first = track("One", state: AndroidPlayback.paused, position: 100_000)
        let next = track("Two", position: 0, updated: 105_000, duration: 200_000)
        #expect(read(&picked, track("One", position: 100_000), first) == [])
        #expect(read(&picked, first, next) == [.flush, .resume])
        // The track ended and the next began: its last seconds are heard,
        // whatever the position of the reading that played.
        var natural = CushionPlan()
        _ = natural.sent(.pause, at: 1)
        let ending = track("Two", position: 198_000, updated: 100_000, duration: 200_000)
        let following = track("Three", position: 0, updated: 102_500, duration: 180_000)
        #expect(read(&natural, ending, following) == [])
        var cut = CushionPlan()
        _ = cut.sent(.pause, at: 1)
        let middle = track("Two", position: 40_000, updated: 100_000, duration: 200_000)
        #expect(read(&cut, middle, following) == [], "a reading that played is no pick, held or not")
    }

    @Test func anotherApplicationsSessionFlushesAndEndsTheHold() {
        var plan = CushionPlan()
        _ = plan.sent(.pause, at: 1)
        let other = track(package: "com.example.other")
        #expect(read(&plan, track(), other) == [.flush, .resume])
        #expect(!plan.held)
    }

    @Test func theFirstSessionReadFlushesNothing() {
        var plan = CushionPlan()
        #expect(read(&plan, nil, track()) == [])
    }

    @Test func aSessionThatIsGoneDropsItsSoundUnlessItPlayedToItsEnd() {
        var held = CushionPlan()
        _ = held.sent(.pause, at: 1)
        #expect(read(&held, track(), nil) == [.flush, .resume])
        // One cut off in the middle of its track: its sound is no one's.
        var cut = CushionPlan()
        #expect(read(&cut, track(), nil) == [.flush])
        // The end of the last track is played out.
        var ended = CushionPlan()
        #expect(read(&ended, track(position: 239_000), nil) == [])
        // Another session that arrives after the gap flushes nothing more.
        #expect(read(&cut, nil, track(package: "com.example.other")) == [])
    }

    @Test func aSessionThatIsGoneIsAtTheEndOfItsTrackWithinTheDepthAndTwoSeconds() {
        // The depth is 3 s: 5 s of the track left is its end, 5.001 s is not.
        var edge = CushionPlan()
        #expect(read(&edge, track(position: 235_000), nil) == [])
        var short = CushionPlan()
        #expect(read(&short, track(position: 234_999), nil) == [.flush])
        // A reading of the media bridge counts on by the host's clock from
        // the time it was read: 3 s of the track are left at the 97th second,
        // and 10 s at the 90th.
        var near = Replay()
        near.read(0, 100_000, duration: 200_000)
        near.gone(at: 97, keeping: true)
        #expect(near.flushes == [])
        var far = Replay()
        far.read(0, 100_000, duration: 200_000)
        far.gone(at: 90, keeping: true)
        #expect(far.flushes == [90])
    }

    // MARK: A Pause the guest does not answer

    @Test func aReadingThatStillPlaysRightAfterThePauseIsFromBeforeIt() {
        var plan = CushionPlan()
        _ = plan.sent(.pause, at: 1)
        let stale = track(position: 61_000, updated: 101_000)
        #expect(read(&plan, track(), stale, at: 1.2) == [], "the pause is still on its way")
        #expect(plan.held)
        // The guest answers: a paused reading ends the wait, and a Play later resumes.
        let paused = track(state: AndroidPlayback.paused, position: 62_000, updated: 102_000)
        #expect(read(&plan, stale, paused, at: 1.5) == [])
        #expect(plan.held && !plan.awaitingGuest)
        let again = track(position: 62_000, updated: 110_000)
        #expect(read(&plan, paused, again, at: 9) == [.resume])
    }

    @Test func aPauseTheGuestNeverAnswersEndsAtItsBound() {
        var plan = CushionPlan()
        _ = plan.sent(.pause, at: 10)
        let playing = track()
        #expect(plan.recheck(playing, at: 11) == [], "not yet")
        #expect(plan.held)
        #expect(plan.recheck(playing, at: 10 + CushionPlan.pauseAnswerBound) == [.resume])
        #expect(!plan.held)
        // A guest that did answer by then leaves the hold alone.
        var answered = CushionPlan()
        _ = answered.sent(.pause, at: 10)
        let paused = track(state: AndroidPlayback.paused)
        _ = read(&answered, playing, paused, at: 10.5)
        #expect(answered.recheck(paused, at: 20) == [])
        #expect(answered.held)
    }

    @Test func aGuestTheHostSuspendedHasNotRefusedThePause() {
        var plan = CushionPlan()
        _ = plan.sent(.pause, at: 10)
        let playing = track()
        // The host suspends the guest 2 s after the Pause: its answer was not
        // due, and what the host's own clock says after that is no answer.
        plan.guest(running: false, at: 12)
        #expect(plan.recheck(playing, at: 13) == [], "3 s of the host's clock passed, not of the guest's")
        #expect(plan.recheck(playing, at: 100) == [], "and a minute is no more")
        #expect(plan.held)
        #expect(abs(plan.answerRemaining(at: 100) - 1.0) < 1e-9, "it has a second of its bound left")
    }

    @Test func aGuestThatReturnsAndAnswersWithinItsBoundKeepsTheHold() {
        var plan = CushionPlan()
        _ = plan.sent(.pause, at: 10)
        let playing = track()
        plan.guest(running: false, at: 12)
        plan.guest(running: true, at: 100)
        #expect(plan.recheck(playing, at: 100.5) == [], "the bound is not spent")
        let paused = track(state: AndroidPlayback.paused)
        #expect(read(&plan, playing, paused, at: 100.6) == [], "the answer is a hold that stays")
        #expect(plan.recheck(playing, at: 200) == [], "nothing is awaited after it")
        #expect(plan.held)
    }

    @Test func aGuestThatReturnsAndStaysPlayingGetsOneResumeAtTheEndOfItsBound() {
        var plan = CushionPlan()
        _ = plan.sent(.pause, at: 10)
        let playing = track()
        plan.guest(running: false, at: 12)
        plan.guest(running: true, at: 100)
        #expect(plan.recheck(playing, at: 100.9) == [], "0.9 s of its 1 s")
        #expect(plan.recheck(playing, at: 101) == [.resume], "the bound of running time was spent")
        #expect(!plan.held)
        #expect(plan.recheck(playing, at: 150) == [], "once")
    }

    @Test func aSecondPauseHasABoundOfItsOwn() {
        var plan = CushionPlan()
        _ = plan.sent(.pause, at: 10)
        plan.guest(running: false, at: 12)
        plan.guest(running: true, at: 20)
        let playing = track()
        let paused = track(state: AndroidPlayback.paused)
        _ = read(&plan, playing, paused, at: 20.1)
        #expect(plan.sent(.play, at: 30) == [.resume])
        #expect(plan.sent(.pause, at: 40) == [.hold])
        #expect(abs(plan.answerRemaining(at: 40) - CushionPlan.pauseAnswerBound) < 1e-9, "the first one's run is not its")
        #expect(plan.recheck(playing, at: 42.9) == [])
        #expect(plan.recheck(playing, at: 43) == [.resume])
    }

    @Test func theRunningTimeOfSeveralStretchesAddsUp() {
        var plan = CushionPlan()
        _ = plan.sent(.pause, at: 10)
        plan.guest(running: false, at: 11)
        plan.guest(running: true, at: 50)
        plan.guest(running: false, at: 51.5)
        plan.guest(running: true, at: 90)
        #expect(abs(plan.answerRemaining(at: 90) - 0.5) < 1e-9, "1 s and 1.5 s of 3")
        #expect(plan.recheck(track(), at: 90.4) == [])
        #expect(plan.recheck(track(), at: 90.5) == [.resume])
        // A guest that was stopped at the Pause has its whole bound from when
        // it runs.
        var late = CushionPlan()
        late.guest(running: false, at: 5)
        _ = late.sent(.pause, at: 10)
        #expect(abs(late.answerRemaining(at: 10) - CushionPlan.pauseAnswerBound) < 1e-9)
        late.guest(running: true, at: 20)
        #expect(abs(late.answerRemaining(at: 21) - 2.0) < 1e-9)
    }

    // MARK: The run

    @Test func theEndOfTheRunDropsWhatIsHeldAndEndsTheHold() {
        var plan = CushionPlan()
        #expect(plan.runEnded() == [])
        _ = plan.sent(.pause, at: 1)
        #expect(plan.runEnded() == [.flush, .resume], "held sound does not play as the run ends")
        #expect(!plan.held)
    }
}

/// The machine carries the plan: only with a cushion, and only what the
/// person's command and the guest's session say.
struct MediaCushionMachineTests {
    private func machine(depth: Int) -> (BackgroundMediaMachine, BackgroundMediaMachine.Environment) {
        var machine = BackgroundMediaMachine()
        var env = BackgroundMediaMachine.Environment()
        env.cushionMilliseconds = depth
        env.mode = .media
        _ = machine.handle(.guestDidStart, env: env, at: 0)
        return (machine, env)
    }

    private func cushions(_ effects: [BackgroundMediaMachine.Effect]) -> [CushionCommand] {
        effects.compactMap { if case .cushion(let command) = $0 { command } else { nil } }
    }

    private func session(
        _ state: Int = AndroidPlayback.playing, position: Int64 = 60_000, updated: Int64 = 100_000,
        title: String = "Tone"
    ) -> MediaSession {
        musicSession(
            state: state, title: title, positionMs: position, updatedMs: updated, durationMs: 240_000, source: .bridge)
    }

    @Test func withNoCushionTheMachineSaysNothingToIt() {
        var (machine, env) = machine(depth: 0)
        let run = machine.runGeneration
        var effects = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        effects += machine.handle(.remote(.pause), env: env, at: 2)
        effects += machine.handle(.remote(.nextTrack), env: env, at: 3)
        #expect(cushions(effects).isEmpty)
        #expect(!effects.contains { if case .armTimer(.cushionCheck, _, _, _) = $0 { true } else { false } })
    }

    @Test func aPausePassedOnHoldsAndArmsTheAnswerTimer() {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        _ = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        let effects = machine.handle(.remote(.pause), env: env, at: 2)
        #expect(cushions(effects) == [.hold])
        #expect(machine.armedTimers[.cushionCheck] != nil)
        // The guest answers: the wait ends.
        let paused = machine.handle(
            .mediaSession(session(AndroidPlayback.paused, position: 62_000, updated: 102_000), uptimeMs: 102_000, guestRun: run),
            env: env, at: 2.4)
        #expect(cushions(paused).isEmpty)
        #expect(machine.armedTimers[.cushionCheck] == nil)
        // A Play resumes at once.
        #expect(cushions(machine.handle(.remote(.play), env: env, at: 5)) == [.resume])
    }

    @Test func aPauseTheGuestDoesNotObeyEndsWhenItsTimerFires() throws {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        _ = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        _ = machine.handle(.remote(.pause), env: env, at: 2)
        let token = try #require(machine.armedTimers[.cushionCheck])
        let effects = machine.handle(.timer(.cushionCheck, token: token), env: env, at: 2 + CushionPlan.pauseAnswerBound)
        #expect(cushions(effects) == [.resume])
    }

    /// The answer timer of the person's Pause goes with the guest's run: a
    /// guest the host suspended refused nothing, and has what was left of its
    /// bound when it runs again.
    private func armedCushionCheck(_ effects: [BackgroundMediaMachine.Effect]) -> Double? {
        for effect in effects {
            if case .armTimer(.cushionCheck, let after, _, _) = effect { return after }
        }
        return nil
    }

    @Test func aSuspendedGuestIsNotAskedForItsAnswerAndGetsTheRestOfItsBoundOnReturn() throws {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        _ = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        let held = machine.handle(.remote(.pause), env: env, at: 2)
        #expect(cushions(held) == [.hold])
        #expect(armedCushionCheck(held) == CushionPlan.pauseAnswerBound)
        // The host suspends the guest 2 s later: the timer stops with it.
        _ = machine.handle(.beginSpacePause, env: env, at: 4)
        #expect(machine.clockPaused)
        #expect(machine.armedTimers[.cushionCheck] == nil)
        // The guest comes back much later: it has a second of its bound left.
        let back = machine.handle(.spacePauseRunning, env: env, at: 20)
        #expect(cushions(back).isEmpty, "no resume at the return")
        let rest = try #require(armedCushionCheck(back))
        #expect(abs(rest - 1.0) < 1e-9)
        #expect(machine.cushion.held)
        // Still playing when the second is over: one resume.
        let token = try #require(machine.armedTimers[.cushionCheck])
        let ended = machine.handle(.timer(.cushionCheck, token: token), env: env, at: 21)
        #expect(cushions(ended) == [.resume])
        #expect(!machine.cushion.held)
    }

    @Test func aGuestThatAnswersPausedAfterItsReturnKeepsTheHold() throws {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        _ = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        _ = machine.handle(.remote(.pause), env: env, at: 2)
        _ = machine.handle(.beginSpacePause, env: env, at: 4)
        _ = machine.handle(.spacePauseRunning, env: env, at: 20)
        let paused = machine.handle(
            .mediaSession(session(AndroidPlayback.paused, position: 62_000, updated: 102_000), uptimeMs: 102_000, guestRun: run),
            env: env, at: 20.5)
        #expect(cushions(paused).isEmpty)
        #expect(machine.cushion.held, "the hold stays: no resume")
        #expect(machine.armedTimers[.cushionCheck] == nil, "and nothing is awaited")
    }

    @Test func aSkipFromTheLockScreenFlushesAndASeekTheSessionReportsFlushesNothing() {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        _ = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        #expect(cushions(machine.handle(.remote(.nextTrack), env: env, at: 2)) == [.flush])
        let sought = session(position: 150_000, updated: 102_000)
        #expect(cushions(machine.handle(.mediaSession(sought, uptimeMs: 102_000, guestRun: run), env: env, at: 2.2)).isEmpty)
    }

    @Test func aCommandTheSessionDoesNotOfferFlushesNothing() {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        let noSkip = musicSession(
            state: AndroidPlayback.playing, actions: [.play, .pause], title: "Tone", positionMs: 60_000,
            updatedMs: 100_000, durationMs: 240_000, source: .bridge)
        _ = machine.handle(.mediaSession(noSkip, uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        let effects = machine.handle(.remote(.nextTrack), env: env, at: 2)
        #expect(!effects.contains { if case .dispatch = $0 { true } else { false } }, "nothing goes to the guest")
        #expect(cushions(effects).isEmpty, "and the cushion keeps its sound")
    }

    @Test func aStopTheMachineSentPlaysTheSoundOutThroughTheAnswerAndTheRemoval() {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        let playing = musicSession(
            state: AndroidPlayback.playing, actions: [.play, .pause, .stop], title: "Tone", positionMs: 60_000,
            updatedMs: 100_000, durationMs: 240_000, source: .bridge)
        _ = machine.handle(.mediaSession(playing, uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        let stop = machine.handle(.remote(.stop), env: env, at: 2)
        #expect(stop.contains { if case .dispatch(.stop, _) = $0 { true } else { false } }, "the guest is asked to stop")
        #expect(cushions(stop).isEmpty, "and the sound plays out")
        let stopped = musicSession(
            state: AndroidPlayback.stopped, actions: [.play], title: "Tone", positionMs: 0, updatedMs: 102_000,
            durationMs: 240_000, source: .bridge)
        #expect(cushions(machine.handle(.mediaSession(stopped, uptimeMs: 102_000, guestRun: run), env: env, at: 2.4)).isEmpty)
        #expect(cushions(machine.handle(.mediaSession(nil, uptimeMs: 103_000, guestRun: run), env: env, at: 3)).isEmpty)
    }

    @Test func switchingTheMediaOffDropsAHeldCushion() {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        _ = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        _ = machine.handle(.remote(.pause), env: env, at: 2)
        #expect(machine.cushion.held)
        env.mode = .pause
        let effects = machine.handle(.modeChanged, env: env, at: 3)
        #expect(cushions(effects).suffix(2) == [.flush, .resume], "no stale sound waits for a later Play")
        #expect(!machine.cushion.held)
    }

    @Test func switchingTheMediaOffAndOnAroundASeekFlushesNothing() {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        _ = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        let sought = session(position: 150_000, updated: 102_000)
        #expect(cushions(machine.handle(.mediaSession(sought, uptimeMs: 102_000, guestRun: run), env: env, at: 2.2)).isEmpty)
        // The mode that passes no media through, and back: nothing is held,
        // and another jump of the position is still no flush.
        env.mode = .pause
        #expect(cushions(machine.handle(.modeChanged, env: env, at: 3)).isEmpty)
        env.mode = .media
        _ = machine.handle(.modeChanged, env: env, at: 4)
        let ahead = session(position: 200_000, updated: 105_000)
        #expect(cushions(machine.handle(.mediaSession(ahead, uptimeMs: 105_000, guestRun: run), env: env, at: 5)).isEmpty)
    }

    /// The frames of the media bridge as the host applies them (no Android
    /// clock on the session, a token for the frame).
    private func bridgeSession(
        _ model: inout MediaBridgeModel, _ serial: UInt32, position: Int64, duration: Int64 = 240_000, at now: Double
    ) throws -> MediaSession {
        let playing = MediaBridgeNow.Playing(
            package: "com.example.music", state: AndroidPlayback.playing, positionMs: position, speed: 1,
            actions: MediaActions([.play, .pause, .skipToNext]).rawValue, usage: 1, contentType: 2, playbackType: 1,
            title: "Track", artist: "", album: "", durationMs: duration, artworkID: 0)
        _ = model.receive(.now(MediaBridgeNow(serial: serial, session: playing)), at: now)
        guard case .session(let value) = model.reading.outcome else { throw BridgeProbeError.unreadable }
        return try #require(value)
    }

    private enum BridgeProbeError: Error { case unreadable }

    @Test func aSeekOnTheShippingBridgeAndANewLengthFlushNothing() throws {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        var bridge = MediaBridgeModel()
        let first = try bridgeSession(&bridge, 1, position: 60_000, at: 1)
        _ = machine.handle(.mediaSession(first, uptimeMs: nil, guestRun: run), env: env, at: 1)
        let sought = try bridgeSession(&bridge, 2, position: 150_000, at: 3)
        #expect(sought.updatedMs == 0, "the bridge states no Android clock")
        #expect(cushions(machine.handle(.mediaSession(sought, uptimeMs: nil, guestRun: run), env: env, at: 3)).isEmpty)
        let longer = try bridgeSession(&bridge, 3, position: 152_000, duration: 241_000, at: 5)
        #expect(cushions(machine.handle(.mediaSession(longer, uptimeMs: nil, guestRun: run), env: env, at: 5)).isEmpty)
    }

    @Test func twoQuickTogglesAskTheGuestAndTheCushionTheSameThings() throws {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        var bridge = MediaBridgeModel()
        let session = try bridgeSession(&bridge, 1, position: 60_000, at: 1)
        _ = machine.handle(.mediaSession(session, uptimeMs: nil, guestRun: run), env: env, at: 1)
        _ = machine.handle(.audio(.outputStarted), env: env, at: 1.2)
        func ops(_ effects: [BackgroundMediaMachine.Effect]) -> [AndroidMediaOp] {
            effects.compactMap { if case .dispatch(let op, _) = $0 { op } else { nil } }
        }
        let first = machine.handle(.remote(.togglePlayPause), env: env, at: 4)
        #expect(ops(first) == [.pause])
        #expect(cushions(first) == [.hold])
        let second = machine.handle(.remote(.togglePlayPause), env: env, at: 4.1)
        #expect(ops(second) == [.play])
        #expect(cushions(second) == [.resume], "what goes to the guest is what the cushion does")
    }

    @Test func aCommandForAnotherCardIsNotTheCushions() {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        _ = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        let other = RemoteCardBinding(package: "com.example.other", run: run)
        #expect(cushions(machine.handle(.remote(.pause, card: other), env: env, at: 2)).isEmpty)
    }

    @Test func aReadingOfAnEarlierRunIsNotTheCushions() {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        _ = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        let stale = machine.handle(
            .mediaSession(session(position: 200_000, updated: 102_000), uptimeMs: 102_000, guestRun: run - 1),
            env: env, at: 2)
        #expect(cushions(stale).isEmpty)
    }

    @Test func theEndOfTheRunDropsAndResumesAHeldOutput() {
        var (machine, env) = machine(depth: 3_000)
        let run = machine.runGeneration
        _ = machine.handle(.mediaSession(session(), uptimeMs: 100_000, guestRun: run), env: env, at: 1)
        _ = machine.handle(.remote(.pause), env: env, at: 2)
        #expect(cushions(machine.handle(.guestDidEnd, env: env, at: 3)) == [.flush, .resume])
        #expect(!machine.cushion.held)
    }
}
