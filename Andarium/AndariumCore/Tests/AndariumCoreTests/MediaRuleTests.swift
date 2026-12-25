// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The rule of what counts as media playback, one vector for each condition
/// and for each row of the table of expected cases.
struct MediaRuleTests {
    private func verdict(
        _ session: MediaSession?, sounding: Bool = true, run: MediaRunConditions = MediaRunConditions(),
        at now: Double = 100, after: Double = 0
    ) -> MediaVerdict {
        MediaRule.verdict(run: run, state: mediaState(session, sounding: sounding, at: now), now: now + after)
    }

    // MARK: Condition 1, the run

    @Test func aNormalBootedRunDoesNotRefuse() {
        #expect(verdict(musicSession()) == .keep)
    }

    @Test func eachRunConditionRefuses() {
        #expect(verdict(musicSession(), run: .init(normalRun: false)) == .refuse(.notANormalRun))
        #expect(verdict(musicSession(), run: .init(booted: false)) == .refuse(.notBooted))
        #expect(verdict(musicSession(), run: .init(stopping: true)) == .refuse(.stopping))
        #expect(verdict(musicSession(), run: .init(pausedForSpace: true)) == .refuse(.pausedForSpace))
        #expect(verdict(musicSession(), run: .init(shuttingDown: true)) == .refuse(.shuttingDown))
    }

    @Test func theRunIsLookedAtBeforeTheSession() {
        #expect(verdict(nil, run: .init(booted: false)) == .refuse(.notBooted))
    }

    // MARK: Condition 2, the session plays

    @Test func noSessionIsNoMedia() {
        #expect(verdict(nil) == .refuse(.noSession))
    }

    @Test func theStatesThatPlay() {
        for state in [3, 4, 5, 6, 8, 9, 10, 11] {
            #expect(verdict(musicSession(state: state)) == .keep, "state \(state)")
        }
    }

    @Test func theStatesThatDoNot() {
        for state in [0, 1, 2, 7, 12, 13, 255, 1_000_000, -1, Int.max, Int.min] {
            #expect(verdict(musicSession(state: state)) == .refuse(.notPlaying), "state \(state)")
        }
    }

    @Test func aSessionThatSaysItsMediaPlaysDoesSoWithOrWithoutSoundAtTheOutput() {
        #expect(mediaState(musicSession(), sounding: false).sessionPlaysMedia)
        #expect(mediaState(musicSession(state: AndroidPlayback.buffering)).sessionPlaysMedia)
        #expect(!mediaState(nil).sessionPlaysMedia)
        #expect(!mediaState(musicSession(state: 2)).sessionPlaysMedia)
        #expect(!mediaState(musicSession(usage: 14)).sessionPlaysMedia)
        #expect(!mediaState(musicSession(playbackType: 2)).sessionPlaysMedia)
    }

    // MARK: Condition 3, local playback

    @Test func castingIsNotLocal() {
        #expect(verdict(musicSession(playbackType: 2)) == .refuse(.notLocal))
        #expect(verdict(musicSession(playbackType: 0)) == .refuse(.notLocal))
        #expect(verdict(musicSession(playbackType: 3)) == .refuse(.notLocal))
    }

    // MARK: Condition 4, the usage

    @Test func unknownAndMediaUsageCount() {
        #expect(verdict(musicSession(usage: 0)) == .keep)
        #expect(verdict(musicSession(usage: 1)) == .keep)
    }

    @Test func everyOtherUsageDoesNot() {
        // Voice communication and its signalling, alarm, the notification
        // family, the assistance family, game, virtual source, assistant,
        // call assistant, emergency, safety, vehicle status, announcement,
        // and a value Android does not define.
        for usage in [2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 1000, 1001, 1002, 1003, 99, -1] {
            #expect(verdict(musicSession(usage: usage)) == .refuse(.notMediaUsage), "usage \(usage)")
        }
    }

    // MARK: Condition 5, the output

    @Test func noSoundAtTheOutputIsNoMedia() {
        #expect(verdict(musicSession(), sounding: false) == .refuse(.noSound))
    }

    @Test func aStreamThatStoppedWithinThreeSecondsStillCounts() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.outputStopped, at: 110)
        for (after, expected) in [(0.0, true), (1.0, true), (3.0, true), (3.01, false), (10.0, false)] {
            #expect(MediaRule.verdict(run: .init(), state: state, now: 110 + after).keeps == expected, "\(after)")
        }
    }

    @Test func aReleasedStreamThatRanStoppedAtThatMoment() {
        // A standby's release leaves the window to run out from the release; it
        // ends nothing at once.
        var state = mediaState(musicSession(), at: 100)
        state.apply(.outputReleased, at: 110)
        #expect(state.output.stream == .stopped(at: 110))
        for (after, expected) in [(0.0, true), (3.0, true), (3.01, false), (10.0, false)] {
            #expect(MediaRule.verdict(run: .init(), state: state, now: 110 + after).keeps == expected, "\(after)")
        }
    }

    @Test func aReleaseInsideTheWindowOfAStoppedStreamKeepsTheStopsOwnTime() {
        // A stop and a release that comes late do not stretch the window.
        var state = mediaState(musicSession(), at: 100)
        state.apply(.outputStopped, at: 110)
        state.apply(.outputReleased, at: 112.9)
        #expect(state.output.stream == .stopped(at: 110))
        #expect(keeps(state, at: 113))
        #expect(!keeps(state, at: 113.01))
        // Nor does a second release, inside the window of the first.
        var released = mediaState(musicSession(), at: 100)
        released.apply(.outputReleased, at: 110)
        released.apply(.outputReleased, at: 112)
        #expect(released.output.stream == .stopped(at: 110))
        #expect(!keeps(released, at: 113.01))
    }

    @Test func aReleaseOutsideTheWindowOfAStoppedStreamLeavesNothing() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.outputStopped, at: 110)
        state.apply(.outputReleased, at: 113.5)
        #expect(state.output.stream == .idle)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 113.5) == .refuse(.noSound))
    }

    @Test func aReleaseOfAStreamThatNeverRanLeavesNothing() {
        var state = mediaState(musicSession(), sounding: false, at: 100)
        state.apply(.outputReleased, at: 110)
        #expect(state.output.stream == .idle)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 110) == .refuse(.noSound))
        // Nor does a second release give a released stream a window.
        var released = mediaState(musicSession(), at: 100)
        released.apply(.outputReleased, at: 110)
        released.apply(.outputReleased, at: 120)
        #expect(released.output.stream == .idle)
    }

    @Test func theGuestsRecoveryFromAnUnderrunFlipsNothingAndItsStartKeepsTheOutput() {
        // Stop, release, prepare and start within about ten milliseconds.
        var state = mediaState(musicSession(), at: 100)
        state.apply(.outputStopped, at: 110)
        state.apply(.outputReleased, at: 110.002)
        for at in [110.002, 110.008] { #expect(keeps(state, at: at), "\(at)") }
        state.apply(.outputStarted, at: 110.01)
        #expect(state.output.stream == .running)
        #expect(keeps(state, at: 400))
    }

    @Test func aStreamThatStartedAgainCounts() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.outputStopped, at: 110)
        state.apply(.outputStarted, at: 150)
        #expect(keeps(state, at: 400))
    }

    @Test func sixtySecondsOfSilenceIsNoMediaUntilSoundIsReported() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.silence, at: 160)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 161) == .refuse(.silent))
        state.apply(.outputStopped, at: 170)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 171) == .refuse(.silent))
        // A stream that opens again is not sound.
        state.apply(.outputStarted, at: 200)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 201) == .refuse(.silent))
        state.apply(.sound, at: 210)
        #expect(keeps(state, at: 211))
    }

    @Test func postStopSilenceLatchesAcrossStreamsUntilSound() {
        // The runtime reports silence once, for the output: a word that
        // arrives when no stream runs still counts, or the host and the
        // runtime would disagree about it until the next stream ends.
        var state = mediaState(musicSession(), sounding: false)
        state.apply(.silence, at: 100)
        #expect(state.output.silent)
        state.apply(.outputStarted, at: 101)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 102) == .refuse(.silent))
        state.apply(.sound, at: 103)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 104).keeps)
    }

    @Test func aSoundDeviceResetEndsASilenceThroughTheSoundEvent() {
        // The runtime reports SOUND when the sound device is reset with a
        // silence in force (runtime audio design, F4). The machine has no
        // input of its own for the reset: it relies on that report.
        var state = mediaState(musicSession(), at: 100)
        state.apply(.silence, at: 160)
        state.apply(.outputReleased, at: 161)
        state.apply(.sound, at: 162)
        state.apply(.outputStarted, at: 163)
        #expect(keeps(state, at: 164))
    }

    // MARK: Condition 6, the reading is current

    @Test func aReadingStandsForItsLifetimeOnTheHostsClock() {
        var state = mediaState(musicSession(), at: 100)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 100 + MediaState.readingLifetime).keeps)
        #expect(
            MediaRule.verdict(run: .init(), state: state, now: 100 + MediaState.readingLifetime + 0.01)
                == .refuse(.staleReading))
        // The guest says the session once more: it stands again from then.
        state.update(session: musicSession(), at: 130)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 169).keeps)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 171) == .refuse(.staleReading))
    }

    @Test func aStateNeverReadIsNoReading() {
        var state = MediaState()
        state.apply(.outputStarted, at: 100)
        #expect(!state.readingIsCurrent(at: 100))
        #expect(state.readingExpiresAt == nil)
    }

    @Test func aQuiescedGuestsOldReadingIsNoWordAfterTheWake() {
        var state = mediaState(musicSession(), at: 100)
        state.quiesced(at: 105)
        state.apply(.outputStarted, at: 120)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 121) == .refuse(.staleReading))
        state.update(session: musicSession(), at: 122)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 123).keeps)
    }

    @Test func theOutputsRefusalComesBeforeTheReadingsAge() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.silence, at: 160)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 500) == .refuse(.silent))
        let stopped = mediaState(musicSession(), sounding: false, at: 100)
        #expect(MediaRule.verdict(run: .init(), state: stopped, now: 500) == .refuse(.noSound))
    }

    @Test func aPausedCardIsKeptWhateverTheAgeOfTheReading() {
        var state = mediaState(musicSession(), at: 100)
        state.update(session: musicSession(state: 2), at: 101)
        state.apply(.outputStopped, at: 101)
        #expect(state.cardIsKept(at: 400))
    }

    // MARK: Silence across streams

    /// Whether the rule keeps the guest at `now`, for a guest whose reader
    /// told the session once more at `now`: these tests are about the output,
    /// and the reader tells the session every ten seconds while it plays.
    private func keeps(_ state: MediaState, at now: Double) -> Bool {
        var read = state
        read.update(session: state.session, at: now)
        return MediaRule.verdict(run: .init(), state: read, now: now).keeps
    }

    @Test func aStreamThatReopensDuringTheGraceIsStillSilent() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.silence, at: 160)
        state.apply(.outputStopped, at: 165)
        state.apply(.outputStarted, at: 170)
        #expect(!keeps(state, at: 171))
        #expect(!keeps(state, at: 400))
        state.apply(.outputReleased, at: 410)
        state.apply(.outputStarted, at: 420)
        #expect(!keeps(state, at: 421))
    }

    @Test func aGuestThatRestartsItsStreamInsideEachGraceNeverStays() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.silence, at: 160)
        var now = 160.0
        for _ in 0..<60 {
            now += 4
            state.apply(.outputStopped, at: now)
            now += 1
            state.apply(.outputStarted, at: now)
            #expect(MediaRule.verdict(run: .init(), state: state, now: now) == .refuse(.silent))
        }
    }

    @Test func soundOnAnyStreamEndsTheSilence() {
        // A muted game's stream is reported silent, then music plays on a
        // stream that opens later: the runtime says sound at its first
        // audible period, and the output is sounding again.
        var state = mediaState(musicSession(), at: 100)
        state.apply(.silence, at: 160)
        state.apply(.outputReleased, at: 165)
        state.apply(.outputStarted, at: 300)
        #expect(!keeps(state, at: 300.5))
        state.apply(.sound, at: 301)
        #expect(keeps(state, at: 302))
        // And it stays sounding when that stream stops and another opens.
        state.apply(.outputStopped, at: 330)
        state.apply(.outputReleased, at: 335)
        state.apply(.outputStarted, at: 900)
        #expect(keeps(state, at: 901))
        #expect(keeps(state, at: 1_200))
    }

    @Test func aStreamAudibleFromItsFirstSampleReplacingASilentOneEndsTheSilence() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.silence, at: 160)
        state.apply(.outputStopped, at: 161)
        state.apply(.outputStarted, at: 170)
        state.apply(.outputStopped, at: 190)
        // The replacing stream is audible at once: the sound event arrives
        // with it, with no silence report of its own before it.
        state.apply(.outputStarted, at: 200)
        state.apply(.sound, at: 200.1)
        #expect(keeps(state, at: 201))
        #expect(keeps(state, at: 400))
    }

    @Test func aGuestRestartClearsWhatWasKnownOfSilence() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.silence, at: 160)
        state.reset()
        state.update(session: musicSession(), at: 200)
        state.apply(.outputStarted, at: 200)
        #expect(keeps(state, at: 201))
    }

    @Test func theOutputSaysWhenItsVerdictNextChanges() {
        var state = MediaState()
        #expect(state.output.soundWindowExpiresAt(at: 0) == nil)
        state.apply(.outputStarted, at: 10)
        #expect(state.output.soundWindowExpiresAt(at: 10) == nil)
        state.apply(.outputStopped, at: 20)
        #expect(state.output.soundWindowExpiresAt(at: 20) == 23)
        // At the boundary itself the stream still counts, and the look
        // is for the instant after it.
        #expect(state.output.isSounding(at: 23))
        #expect(state.output.soundWindowExpiresAt(at: 23) == 23)
        #expect(!state.output.isSounding(at: 23.01))
        #expect(state.output.soundWindowExpiresAt(at: 23.01) == nil)
        // A silent or running output waits on no time.
        state.apply(.outputStarted, at: 30)
        state.apply(.silence, at: 90)
        state.apply(.outputStopped, at: 91)
        #expect(state.output.soundWindowExpiresAt(at: 91) == nil)
    }

    @Test func interruptionAndRouteEventsDoNotTouchTheStream() {
        var state = mediaState(musicSession())
        for event in [AudioEvent.interruptionBegan, .interruptionEnded(shouldResume: true), .routeLost] {
            state.apply(event, at: 101)
        }
        #expect(MediaRule.verdict(run: .init(), state: state, now: 102).keeps)
    }

    @Test func aClockThatRunsBackwardsDoesNotExpireTheWindow() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.outputStopped, at: 110)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 50).keeps)
    }

    // MARK: The table of expected cases

    @Test func aMusicPodcastOrAudiobookAppIsKept() {
        #expect(verdict(musicSession(package: "org.example.podcasts", usage: 1)) == .keep)
    }

    @Test func aVideoAppWithASessionIsKeptAtTheEdgeAndAndroidDecidesTheRest() {
        // A video app whose playback service publishes a session, with media
        // usage: kept at the edge, then paused by Android's screen-off rules.
        #expect(verdict(musicSession(package: "org.example.video", usage: 1)) == .keep)
    }

    @Test func aVideoViewerThatPublishesNoSessionIsNotKept() {
        // The image's own gallery plays video with no media session at all,
        // so the rule sees nothing playing and the guest pauses at the edge.
        #expect(verdict(nil) == .refuse(.noSession))
    }

    @Test func aGameWithNoSessionIsNotKept() {
        #expect(verdict(nil) == .refuse(.noSession))
    }

    @Test func aGameWithASessionOfGameUsageIsNotKept() {
        #expect(verdict(musicSession(usage: 14)) == .refuse(.notMediaUsage))
    }

    @Test func aGameWithAMediaSessionIsKeptUntilItPausesItself() {
        #expect(verdict(musicSession(package: "org.example.game", usage: 1)) == .keep)
        #expect(verdict(musicSession(package: "org.example.game", state: 2)) == .refuse(.notPlaying))
    }

    @Test func aPageInABrowserWithNoSessionIsNotKept() {
        #expect(verdict(nil, sounding: true) == .refuse(.noSession))
    }

    @Test func aCallIsNotKeptWhetherOrNotItHasASession() {
        #expect(verdict(nil) == .refuse(.noSession))
        #expect(verdict(musicSession(usage: 2)) == .refuse(.notMediaUsage))
        #expect(verdict(musicSession(usage: 3)) == .refuse(.notMediaUsage))
    }

    @Test func anAlarmAndNavigationVoiceAreNotKept() {
        #expect(verdict(musicSession(usage: 4)) == .refuse(.notMediaUsage))
        #expect(verdict(musicSession(usage: 12)) == .refuse(.notMediaUsage))
    }

    @Test func aSessionStuckPlayingWithNoSoundIsNotKept() {
        #expect(verdict(musicSession(), sounding: false) == .refuse(.noSound))
    }

    @Test func castingIsNotKept() {
        #expect(verdict(musicSession(playbackType: 2)) == .refuse(.notLocal))
    }

    @Test func anAppPlayingDigitalSilenceIsNotKeptAfterSixtySeconds() {
        var state = mediaState(musicSession())
        state.apply(.silence, at: 160)
        #expect(MediaRule.verdict(run: .init(), state: state, now: 160) == .refuse(.silent))
    }

    @Test func aPausedSessionIsNotKept() {
        #expect(verdict(musicSession(state: 2)) == .refuse(.notPlaying))
    }

    // MARK: The grace period

    @Test func theGraceIsTenSecondsAndTwentyFiveWhileTheSessionWaits() {
        #expect(MediaRule.grace(for: nil) == 10)
        #expect(MediaRule.grace(for: musicSession(state: 2)) == 10)
        #expect(MediaRule.grace(for: musicSession(state: 3)) == 10)
        #expect(MediaRule.grace(for: musicSession(state: AndroidPlayback.buffering)) == 25)
        #expect(MediaRule.grace(for: musicSession(state: AndroidPlayback.connecting)) == 25)
        #expect(MediaRule.grace(for: musicSession(state: AndroidPlayback.skippingToNext)) == 10)
    }
}

struct MediaStateTests {
    /// Android plays `session` and its sound reaches the output from `now`.
    private func playing(_ state: inout MediaState, _ session: MediaSession, at now: Double) {
        state.update(session: session, at: now)
        state.apply(.outputStarted, at: now)
    }

    @Test func aSessionThatPlayedKeepsItsCardForTenMinutesFromWhenItStopped() {
        var state = MediaState()
        playing(&state, musicSession(), at: 100)
        state.update(session: musicSession(state: 2), at: 200)
        #expect(state.cardIsKept(at: 200))
        #expect(state.cardIsKept(at: 200 + 600))
        #expect(!state.cardIsKept(at: 200 + 600.5))
    }

    @Test func aLongTrackPausedAfterFifteenMinutesKeepsItsCard() {
        var state = MediaState()
        playing(&state, musicSession(), at: 100)
        // Nothing changed for a quarter of an hour, then the person paused.
        state.update(session: musicSession(state: 2), at: 100 + 900)
        state.apply(.outputStopped, at: 100 + 900)
        #expect(state.cardIsKept(at: 100 + 900 + 599))
        #expect(!state.cardIsKept(at: 100 + 900 + 601))
    }

    @Test func aCardIsMeasuredFromTheEndOfThePlayingNotFromTheRelease() {
        var state = MediaState()
        playing(&state, musicSession(), at: 100)
        state.apply(.outputStopped, at: 150)
        // Twenty minutes after the media played, the guest still says PLAYING.
        state.update(session: musicSession(), at: 100 + 1_200)
        #expect(!state.cardIsKept(at: 100 + 1_200))
        #expect(!state.isPlayingNow(at: 100 + 1_200))
    }

    @Test func aSessionThatSaysPlayingButWasNeverHeardHasNoCard() {
        var state = MediaState()
        state.update(session: musicSession(), at: 100)
        #expect(!state.isPlayingNow(at: 101))
        #expect(!state.cardIsKept(at: 101))
        state.apply(.outputStarted, at: 102)
        #expect(state.isPlayingNow(at: 103) && state.cardIsKept(at: 103))
    }

    @Test func aSessionThatNeverPlayedHasNoCard() {
        var state = MediaState()
        state.update(session: musicSession(state: 2), at: 100)
        #expect(!state.cardIsKept(at: 101))
    }

    @Test func anotherAppsPausedSessionDoesNotInheritTheCard() {
        var state = MediaState()
        playing(&state, musicSession(package: "com.example.a"), at: 100)
        state.update(session: musicSession(package: "com.example.b", state: 2), at: 101)
        #expect(!state.cardIsKept(at: 102))
    }

    @Test func aSessionThatGoesTakesTheCardWithIt() {
        var state = MediaState()
        playing(&state, musicSession(), at: 100)
        state.update(session: nil, at: 101)
        state.update(session: musicSession(state: 2), at: 102)
        #expect(!state.cardIsKept(at: 103))
    }

    @Test func aFrameThatStatesNoTimeIsCarriedFromItsArrival() {
        // The media bridge states the position as of the frame, and no update
        // time and no Android clock.
        let session = musicSession(
            actions: [.seekTo], positionMs: 0, updatedMs: 0, durationMs: 3_600_000, source: .bridge)
        var state = MediaState()
        playing(&state, session, at: 100)
        #expect(state.positionSeconds(at: 100) == 0)
        #expect(state.positionSeconds(at: 400) == 300)
        // A paused session, or one that is not heard, stands still.
        state.update(session: musicSession(state: 2, positionMs: 300_000, updatedMs: 0, source: .bridge), at: 400)
        #expect(state.positionSeconds(at: 900) == 300)
        // Another frame states the position afresh.
        state.update(session: musicSession(positionMs: 10_000, updatedMs: 0, source: .bridge), at: 900)
        state.apply(.outputStarted, at: 900)
        #expect(state.positionSeconds(at: 910) == 20)
    }

    @Test func aReadingOfTheFrameTheHostHoldsDoesNotStepThePositionBack() {
        // The tool writes a frame when the session says something new, and not
        // while it plays smoothly, so every read in between returns the same
        // frame with the position it had when it was written.
        let frame = musicSession(
            actions: [.seekTo], positionMs: 71_000, updatedMs: 0, durationMs: 231_000, source: .bridge, frame: 1)
        var state = MediaState()
        playing(&state, frame, at: 20)
        #expect(state.positionSeconds(at: 22) == 73)
        // The channel reads again after a command and every ten seconds.
        state.update(session: frame, at: 22)
        #expect(state.positionSeconds(at: 22) == 73)
        #expect(state.positionSeconds(at: 25) == 76)
        state.update(session: frame, at: 30)
        #expect(state.positionSeconds(at: 30) == 81)
        state.update(session: frame, at: 40)
        #expect(state.positionSeconds(at: 40) == 91)
    }

    @Test func aReadingOfTheSameFrameRenewsTheReadingsLifetime() {
        let frame = musicSession(positionMs: 71_000, durationMs: 231_000, source: .bridge, frame: 1)
        var state = MediaState()
        playing(&state, frame, at: 20)
        #expect(state.readingExpiresAt == 20 + MediaState.readingLifetime)
        state.update(session: frame, at: 55)
        #expect(state.readingExpiresAt == 55 + MediaState.readingLifetime)
        #expect(state.readingIsCurrent(at: 90) && state.positionSeconds(at: 90) == 141)
    }

    @Test func aNewFrameAnchorsThePositionAgain() {
        var state = MediaState()
        playing(&state, musicSession(positionMs: 71_000, durationMs: 231_000, source: .bridge, frame: 1), at: 20)
        // A seek, a new track, a restart at 0:00: the tool wrote a new frame.
        state.update(session: musicSession(positionMs: 150_000, durationMs: 231_000, source: .bridge, frame: 2), at: 25)
        #expect(state.positionSeconds(at: 25) == 150)
        state.update(session: musicSession(positionMs: 0, durationMs: 231_000, source: .bridge, frame: 3), at: 30)
        #expect(state.positionSeconds(at: 30) == 0 && state.positionSeconds(at: 31) == 1)
        // A frame that only repeats the position the host already carries is
        // still the tool's word, and anchors.
        state.update(session: musicSession(positionMs: 4_000, durationMs: 231_000, source: .bridge, frame: 4), at: 33)
        #expect(state.positionSeconds(at: 33) == 4)
    }

    @Test func aFrameOfAnotherStreamAnchorsEvenWithTheSameToolSerial() {
        // The host's tokens go on across streams: the second stream's first
        // frame is not the first stream's last, whatever serial each carried.
        var first = MediaBridgeModel()
        _ = first.receive(bridgeNow(serial: 1, positionMs: 71_000), at: 20)
        var state = MediaState()
        guard case .session(let held?) = first.reading.outcome else { Issue.record("no session"); return }
        playing(&state, held, at: 20)
        var second = MediaBridgeModel(tokensAfter: first.lastToken, framesAfter: first.lastFrame)
        _ = second.receive(bridgeNow(serial: 1, positionMs: 5_000), at: 40)
        guard case .session(let next?) = second.reading.outcome else { Issue.record("no session"); return }
        state.update(session: next, at: 40)
        #expect(state.positionSeconds(at: 40) == 5)
    }

    @Test func theNowPlayingPositionNeverStepsBackOnARead() {
        // The recording: 1:13 shown, then 1:11 after the channel read the
        // bridge's held frame again, and 1:11 once more on the ten-second read.
        var model = MediaBridgeModel()
        _ = model.receive(bridgeNow(serial: 1, positionMs: 71_000), at: 20)
        var state = MediaState()
        var publication = NowPlayingPublication()
        var shown: [Double] = []
        func read(at now: Double) {
            guard case .session(let session?) = model.reading.outcome else { Issue.record("no session"); return }
            state.update(session: session, at: now)
            if now == 20 { state.apply(.outputStarted, at: now) }
            if let plan = NowPlayingPlan.make(state: state, mode: .media, now: now),
               publication.shouldPublish(plan, now: now), let elapsed = plan.elapsedSeconds {
                shown.append(elapsed)
            }
        }
        for now in [20.0, 22.0, 23.0, 30.0, 40.0, 50.0] { read(at: now) }
        #expect(shown == [71], "only the first plan is published: \(shown)")
        #expect(state.positionSeconds(at: 52) == 103)
    }

    private func bridgeNow(serial: UInt32, positionMs: Int64) -> MediaBridgeEvent {
        .now(MediaBridgeNow(
            serial: serial,
            session: MediaBridgeNow.Playing(
                package: "com.example.music", state: AndroidPlayback.playing, positionMs: positionMs, speed: 1,
                actions: MediaActions([.play, .pause, .playPause, .seekTo]).rawValue, usage: 1, contentType: 2,
                playbackType: 1, title: "Song", artist: "Artist", album: "Album", durationMs: 231_000, artworkID: 0)))
    }

    @Test func thePositionStandsStillWhenNothingPlays() {
        let session = musicSession(
            actions: [.seekTo], positionMs: 60_000, updatedMs: 0, durationMs: 3_600_000, source: .bridge)
        var state = MediaState()
        // The session says it plays and the output runs nothing: no time counts.
        state.update(session: session, at: 100)
        #expect(state.positionSeconds(at: 340) == 60)
        // The stream starts: the position moves from where it stood.
        state.apply(.outputStarted, at: 340)
        #expect(state.positionSeconds(at: 355) == 75)
        // It stops and is released, and the guest is quiesced for a long time.
        state.apply(.outputStopped, at: 355)
        state.apply(.outputReleased, at: 356)
        #expect(state.positionSeconds(at: 900) == 75)
        // It runs again: from there.
        state.apply(.outputStarted, at: 900)
        #expect(state.positionSeconds(at: 910) == 85)
        // A session that stops playing stops the count too.
        state.update(session: musicSession(state: 2, positionMs: 85_000, updatedMs: 0, source: .bridge), at: 910)
        #expect(state.positionSeconds(at: 2_000) == 85)
    }

    @Test func androidsClockCarriesOnlyWhatPlayedSinceTheRead() {
        var state = MediaState()
        let session = musicSession(positionMs: 100_000, updatedMs: 900_000)
        state.update(session: session, uptimeMs: 1_000_000, at: 100)
        // Android says the position was taken 100 s before the read.
        #expect(state.positionSeconds(at: 100) == 200)
        // The output has not run since: the host's time does not count.
        #expect(state.positionSeconds(at: 700) == 200)
        state.apply(.outputStarted, at: 700)
        state.apply(.outputStopped, at: 710)
        #expect(state.positionSeconds(at: 5_000) == 210)
    }

    @Test func theGuestsUptimeIsUntrusted() {
        var state = MediaState()
        let session = musicSession(positionMs: 0, updatedMs: Int64.max - 11_000)
        state.update(session: session, uptimeMs: Int64.max - 1_000, at: 100)
        state.apply(.outputStarted, at: 100)
        // Saturating, never negative, and the position does not jump back.
        for later in [100.0, 102, 5_000, 1e12] {
            let uptime = try! #require(state.androidUptimeMs(at: later))
            #expect(uptime >= 0)
        }
        #expect(state.androidUptimeMs(at: 102) == Int64.max)
        #expect(state.positionSeconds(at: 100) == 10)
        let elapsed = try! #require(state.positionSeconds(at: 102))
        #expect(elapsed >= 10 && elapsed <= 12)
        // A negative time is no time.
        var none = MediaState()
        none.update(session: musicSession(), uptimeMs: -5, at: 100)
        #expect(none.androidUptimeMs(at: 101) == nil)
        none.update(session: musicSession(), uptimeMs: Int64.min, at: 100)
        #expect(none.androidUptimeMs(at: 101) == nil)
    }

    @Test func androidsClockCarriesThePositionToNow() {
        var state = MediaState()
        let session = musicSession(positionMs: 100_000, updatedMs: 900_000)
        state.update(session: session, uptimeMs: 1_000_000, at: 100)
        state.apply(.outputStarted, at: 100)
        #expect(state.androidUptimeMs(at: 100) == 1_000_000)
        #expect(state.androidUptimeMs(at: 160) == 1_060_000)
        #expect(state.positionSeconds(at: 100) == 200)
        #expect(state.positionSeconds(at: 160) == 260)
        // A paused session stands still.
        state.update(session: musicSession(state: 2, positionMs: 100_000, updatedMs: 900_000), at: 160)
        #expect(state.positionSeconds(at: 400) == 100)
    }

    // MARK: One definition of the position

    @Test func aSilentOutputFreezesThePositionAndASkipIsFromThere() {
        // N7: the output was reported silent; a bridge frame at 60 s with rate
        // one arrives, and 240 s later a Skip Forward must land at 75 s, not
        // at the 315 s that counting the silent time would give.
        let session = musicSession(
            actions: [.seekTo], positionMs: 60_000, updatedMs: 0, durationMs: 3_600_000, source: .bridge)
        var state = MediaState()
        state.apply(.outputStarted, at: 100)
        state.apply(.silence, at: 160)
        state.update(session: session, at: 160)
        #expect(!state.position!.isAdvancing)
        #expect(state.positionSeconds(at: 400) == 60)
        #expect(NowPlayingPlan.op(for: .skipForward(seconds: 15), state: state, now: 400) == .seek(positionMs: 75_000))
        // Sound again: the position moves from where it stood.
        state.apply(.sound, at: 400)
        #expect(state.positionSeconds(at: 410) == 70)
    }

    @Test func aMetadataOnlyUpdateKeepsThePositionItHasComeToStandAt() {
        // N13: a title-only frame that omits Android's clock must not read the
        // position afresh (84 s would become 0 s, or count quiesced time).
        let first = musicSession(positionMs: 0, updatedMs: 20_000)
        var state = MediaState()
        state.update(session: first, uptimeMs: 100_000, at: 100)
        state.apply(.outputStarted, at: 100)
        #expect(state.positionSeconds(at: 100) == 80)
        var retitled = first
        retitled.title = "Another title"
        state.update(session: retitled, at: 104)
        #expect(state.positionSeconds(at: 104) == 84)
        #expect(state.positionSeconds(at: 106) == 86)
        // After the stream stopped and the guest was quiesced for a long time.
        state.apply(.outputStopped, at: 110)
        state.apply(.outputReleased, at: 111)
        state.quiesced(at: 112)
        retitled.title = "A third"
        state.update(session: retitled, at: 5_000)
        #expect(state.positionSeconds(at: 5_000) == 90)
        // A frame that changes the position reads afresh, from Android's clock.
        state.update(session: musicSession(positionMs: 5_000, updatedMs: 20_000), at: 5_001)
        #expect(state.positionSeconds(at: 5_001) == 5 + (100_000 + 4_901_000 - 20_000) / 1000.0)
    }

    @Test func thePositionNeverMovesWhileTheGuestIsQuiescedOrPaused() {
        let session = musicSession(positionMs: 10_000, updatedMs: 0, source: .bridge)
        var state = MediaState()
        state.update(session: session, at: 100)
        state.apply(.outputStarted, at: 100)
        #expect(state.positionSeconds(at: 110) == 20)
        state.quiesced(at: 110)
        #expect(state.positionSeconds(at: 9_000) == 20)
        // A start that reaches a guest that is not live changes nothing.
        state.apply(.outputStarted, guestLive: false, at: 9_000)
        #expect(state.positionSeconds(at: 9_010) == 20)
        state.update(session: musicSession(state: 2, positionMs: 20_000, source: .bridge), at: 9_020)
        state.apply(.outputStarted, at: 9_020)
        #expect(state.positionSeconds(at: 9_100) == 20)
    }

    // MARK: Evidence ages

    @Test func aFreshBufferingFrameIsEvidenceBeforeAnyStreamStarted() {
        // N11: BUFFERING arrives on the first playback after a guest start,
        // with no PCM stream yet; a route loss 0.4 s later must find evidence.
        var state = MediaState()
        state.update(session: musicSession(state: AndroidPlayback.buffering), at: 100)
        #expect(state.isActive(at: 100.4))
        #expect(state.isActive(at: 125))
        #expect(!state.isActive(at: 125.1))
    }

    @Test func aFrameThatRepeatsWhatTheSessionSaidDoesNotRenewTheEvidence() {
        // The stale-state item: a PLAYING frame 0.2 s after the stream was
        // released must not authorise a Pause ten minutes later.
        var state = mediaState(musicSession(), at: 100)
        state.apply(.outputStopped, at: 110)
        state.apply(.outputReleased, at: 110)
        #expect(state.isActive(at: 110))
        state.update(session: musicSession(), at: 110.2)
        #expect(state.isActive(at: 120))
        #expect(!state.isActive(at: 120.1))
        state.update(session: musicSession(), at: 710.2)
        #expect(!state.isActive(at: 710.2))
        state.update(session: musicSession(title: "Same, retitled"), at: 710.4)
        #expect(!state.isActive(at: 710.4))
        // The session playing afresh (it paused, then plays) is evidence again.
        state.update(session: musicSession(state: 2), at: 711)
        state.update(session: musicSession(), at: 712)
        #expect(state.isActive(at: 712))
    }

    @Test func aSoundingOutputIsEvidenceForAsLongAsItRunsAndTenSecondsAfter() {
        var state = mediaState(musicSession(), at: 100)
        #expect(state.isActive(at: 100_000))
        state.apply(.outputStopped, at: 200)
        #expect(state.isActive(at: 210))
        #expect(!state.isActive(at: 210.1))
        // The wait of a buffering session is longer.
        var waiting = mediaState(musicSession(state: AndroidPlayback.buffering), at: 100)
        waiting.apply(.outputStopped, at: 200)
        #expect(waiting.isActive(at: 210.1))
        #expect(!waiting.isActive(at: 225.1))
    }

    @Test func silenceEndsEvidenceAndASessionThatIsNotMediaHasNone() {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.silence, at: 160)
        #expect(!state.isActive(at: 160))
        #expect(!mediaState(musicSession(usage: 14), at: 100).isActive(at: 100))
        #expect(!mediaState(musicSession(state: 2), at: 100).isActive(at: 100))
        #expect(!mediaState(musicSession(playbackType: 2), at: 100).isActive(at: 100))
    }

    @Test func aSilenceMasksTheEvidenceOfAFrameAndTheSoundReturnsIt() {
        // Silence is a level: a silence gone before anyone looks changes nothing.
        var state = mediaState(musicSession(), sounding: false, at: 100)
        state.apply(.silence, at: 101)
        #expect(!state.isActive(at: 101))
        state.apply(.sound, at: 102)
        #expect(state.isActive(at: 102))
        #expect(!state.isActive(at: 111))
    }

    @Test func aWaitingSessionStaysActiveThroughASilenceWhileNoStreamRuns() {
        var state = mediaState(musicSession(state: 6), sounding: false, at: 100)
        state.apply(.silence, at: 101)
        #expect(state.isActive(at: 101))
        #expect(state.isActive(at: 125))
        #expect(!state.isActive(at: 125.1))
        // Once a stream runs, its silence is silence.
        var running = mediaState(musicSession(state: 6), at: 100)
        running.apply(.silence, at: 101)
        #expect(!running.isActive(at: 101))
    }

    @Test func aWaitingFrameThatRepeatsAfterItsBoundRenewsNothing() {
        var state = mediaState(musicSession(state: 6), sounding: false, at: 100)
        #expect(state.isActive(at: 120))
        state.update(session: musicSession(state: 6), at: 140)
        #expect(!state.isActive(at: 140))
    }

    @Test func castingAndGameUsageNeverEarnACard() {
        var state = MediaState()
        state.update(session: musicSession(playbackType: 2), at: 100)
        state.update(session: musicSession(state: 2, playbackType: 2), at: 101)
        #expect(!state.cardIsKept(at: 102))
        state.update(session: musicSession(usage: 14), at: 103)
        state.update(session: musicSession(state: 2, usage: 14), at: 104)
        #expect(!state.cardIsKept(at: 105))
    }

    @Test func resetForgetsEverything() {
        var state = mediaState(musicSession())
        state.reset()
        #expect(state == MediaState())
    }

    @Test func aPackageNameIsValidatedByTheShapeAndroidGivesIt() {
        for good in ["com.example.app", "a.b", "com.example.app_2", "_x.y", "Com.Example", "single", "a1.b2"] {
            #expect(MediaSession.isPackageName(good), "\(good)")
        }
        for bad in ["", ".", "a.", ".a", "a..b", "1a.b", "a.1b", "a b", "a/b", "a-b", "é.x", "a.b\n", "a.b\0",
                    String(repeating: "a", count: 256), "../x"] {
            #expect(!MediaSession.isPackageName(bad), "\(bad)")
        }
        #expect(MediaSession.isPackageName(String(repeating: "a", count: 255)))
    }

    /// Where a session read when Android's clock said `uptimeMs` stands.
    private func read(_ session: MediaSession, uptimeMs: Int64?) -> Double? {
        var state = MediaState()
        state.update(session: session, uptimeMs: uptimeMs, at: 100)
        return state.positionSeconds(at: 100)
    }

    @Test func thePositionIsCarriedForwardWhilePlayingAndBounded() {
        let playing = musicSession(positionMs: 10_000, updatedMs: 5_000, speed: 2)
        #expect(read(playing, uptimeMs: 8_000) == 16)
        #expect(read(playing, uptimeMs: nil) == 10)
        #expect(read(playing, uptimeMs: 4_000) == 10)
        // A day at most, whatever the figures say.
        let stale = musicSession(positionMs: 0, updatedMs: 1)
        #expect(read(stale, uptimeMs: Int64.max) == 86_400.0)
        #expect(read(musicSession(state: 2, positionMs: 10_000, updatedMs: 5_000), uptimeMs: 99_000) == 10)
        #expect(read(musicSession(positionMs: -1), uptimeMs: 1) == nil)
        let bounded = musicSession(positionMs: 59_000, updatedMs: 1_000, durationMs: 60_000)
        #expect(read(bounded, uptimeMs: 31_000) == 60)
    }

    @Test func theRateIsTheSpeedWhilePlayingAndZeroOtherwise() {
        #expect(musicSession(speed: 1.5).playbackRate == 1.5)
        #expect(musicSession(state: 2, speed: 1.5).playbackRate == 0)
        #expect(musicSession(speed: 0).playbackRate == 1)
        #expect(musicSession(speed: -2).playbackRate == 1)
        #expect(musicSession(speed: .nan).playbackRate == 1)
        #expect(musicSession(speed: .infinity).playbackRate == 1)
        #expect(musicSession(speed: 1e9).playbackRate == 16)
        // A session that waits stands still, whatever its speed says.
        #expect(musicSession(state: AndroidPlayback.buffering, speed: 1).playbackRate == 0)
        #expect(musicSession(state: AndroidPlayback.connecting, speed: 1).playbackRate == 0)
        #expect(musicSession(state: AndroidPlayback.skippingToNext, speed: 1).playbackRate == 1)
        #expect(musicSession(state: AndroidPlayback.fastForwarding, speed: 2).playbackRate == 2)
        // A rewind runs backwards, at the speed's own sign and bound.
        #expect(musicSession(state: AndroidPlayback.rewinding, speed: -2).playbackRate == -2)
        #expect(musicSession(state: AndroidPlayback.rewinding, speed: -1e9).playbackRate == -16)
        #expect(musicSession(state: AndroidPlayback.rewinding, speed: 0).playbackRate == -1)
        #expect(musicSession(state: AndroidPlayback.rewinding, speed: .nan).playbackRate == -1)
        let rewinding = musicSession(
            state: AndroidPlayback.rewinding, positionMs: 100_000, updatedMs: 10_000, speed: -2)
        #expect(read(rewinding, uptimeMs: 20_000) == 80)
        #expect(read(rewinding, uptimeMs: 1_000_000) == 0)
    }
}
