// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

struct NowPlayingPlanTests {
    private func plan(
        _ session: MediaSession?, mode: BackgroundMode = .media, now: Double = 100, uptimeMs: Int64? = nil,
        appLabel: String? = nil, sounding: Bool = true
    ) -> NowPlayingPlan? {
        NowPlayingPlan.make(
            state: mediaState(session, uptimeMs: uptimeMs, sounding: sounding), mode: mode, now: now,
            appLabel: appLabel)
    }

    // MARK: When a card shows

    @Test func aPlayingSessionHasACard() throws {
        let card = try #require(plan(musicSession(), uptimeMs: 3_000))
        #expect(card.package == "com.example.music")
        #expect(card.title == "Tone" && card.artist == "Probe" && card.album == "Album")
        #expect(card.playback == .playing)
        #expect(card.rate == 1)
        #expect(card.durationSeconds == nil)
        #expect(!card.isLiveStream)
    }

    @Test func thePauseModeShowsNothing() {
        #expect(plan(musicSession(), mode: .pause) == nil)
        for mode in [BackgroundMode.media, .pictureInPicture] {
            #expect(plan(musicSession(), mode: mode) != nil)
        }
    }

    @Test func noSessionNoCard() {
        #expect(plan(nil) == nil)
    }

    @Test func castingAndOtherUsageHaveNoCard() {
        #expect(plan(musicSession(playbackType: 2)) == nil)
        #expect(plan(musicSession(usage: 14)) == nil)
        #expect(plan(musicSession(usage: 2)) == nil)
    }

    @Test func aPausedSessionKeepsItsCardForTenMinutes() throws {
        var state = MediaState()
        state.update(session: musicSession(), at: 100)
        state.apply(.outputStarted, at: 100)
        state.update(session: musicSession(state: 2), at: 200)
        let card = try #require(NowPlayingPlan.make(state: state, mode: .media, now: 300))
        #expect(card.playback == .paused)
        #expect(card.rate == 0)
        #expect(NowPlayingPlan.make(state: state, mode: .media, now: 200 + 600) != nil)
        #expect(NowPlayingPlan.make(state: state, mode: .media, now: 200 + 601) == nil)
    }

    @Test func aPausedSessionThatNeverPlayedHasNoCard() {
        var state = MediaState()
        state.update(session: musicSession(state: 2), at: 100)
        #expect(NowPlayingPlan.make(state: state, mode: .media, now: 101) == nil)
    }

    @Test func aSessionThatSaysPlayingWithNoSoundShowsPausedWhileItsCardLasts() throws {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.outputStopped, at: 110)
        let card = try #require(NowPlayingPlan.make(state: state, mode: .media, now: 200))
        #expect(card.playback == .paused)
        #expect(card.rate == 0)
        // Twenty minutes on, with the guest still saying PLAYING, no card.
        #expect(NowPlayingPlan.make(state: state, mode: .media, now: 110 + 1_200) == nil)
    }

    @Test func aSessionThatSaysPlayingAndWasNeverHeardHasNoCard() {
        #expect(plan(musicSession(), sounding: false) == nil)
    }

    // MARK: Whether the card says paused

    /// `showsPaused` is the card's own verdict: a card that shows and says
    /// paused, and none else.
    @Test func theCardSaysPausedExactlyWhenItShowsAndIsNotPlaying() throws {
        var paused = MediaState()
        paused.update(session: musicSession(), at: 100)
        paused.apply(.outputStarted, at: 100)
        paused.update(session: musicSession(state: AndroidPlayback.paused), at: 200)
        #expect(NowPlayingPlan.showsPaused(state: paused, mode: .media, now: 201))
        #expect(NowPlayingPlan.make(state: paused, mode: .media, now: 201)?.playback == .paused)
        // Not in the Pause mode, and not once the card has gone.
        #expect(!NowPlayingPlan.showsPaused(state: paused, mode: .pause, now: 201))
        #expect(!NowPlayingPlan.showsPaused(state: paused, mode: .media, now: 200 + 601))
        // A session that plays, a session that was never heard, and none.
        #expect(!NowPlayingPlan.showsPaused(state: mediaState(musicSession(), at: 100), mode: .media, now: 101))
        #expect(!NowPlayingPlan.showsPaused(state: mediaState(musicSession(), sounding: false), mode: .media, now: 101))
        #expect(!NowPlayingPlan.showsPaused(state: MediaState(), mode: .media, now: 101))
        // A session that says playing while no sound reaches the output.
        var silent = mediaState(musicSession(), at: 100)
        silent.apply(.outputStopped, at: 110)
        #expect(NowPlayingPlan.showsPaused(state: silent, mode: .media, now: 200))
    }

    @Test func theCardCarriesThePositionByAndroidsClockAndRewindsBackwards() throws {
        var state = MediaState()
        let session = musicSession(
            state: AndroidPlayback.rewinding, positionMs: 400_000, updatedMs: 900_000, speed: -2)
        state.update(session: session, uptimeMs: 1_000_000, at: 100)
        state.apply(.outputStarted, at: 100)
        let card = try #require(NowPlayingPlan.make(state: state, mode: .media, now: 110))
        #expect(card.rate == -2)
        // 110 s of Android's clock since the update at -2: 400 s - 220 s.
        #expect(card.elapsedSeconds == 180)
    }

    // MARK: Text

    @Test func theTextIsSanitised() throws {
        let card = try #require(plan(musicSession(
            title: "  evil\u{202E}gpj.exe\n", artist: "\u{200B}Artist\u{0}", album: "\u{202E}")))
        #expect(card.title == "evilgpj.exe")
        #expect(card.artist == "Artist")
        #expect(card.album == nil)
    }

    @Test func aTitleThatDrawsNothingTakesTheAppsLabel() throws {
        for title in ["\u{FE0F}", "\u{301}", "\u{200D}\u{FE0F}", "\u{3164}", "\u{2800}"] {
            #expect(try #require(plan(musicSession(title: title), appLabel: "Twelve")).title == "Twelve")
            #expect(try #require(plan(musicSession(title: title))).title == nil)
        }
    }

    @Test func anEmptyTitleTakesTheAppsLabelElseIsLeftOut() throws {
        #expect(try #require(plan(musicSession(title: ""), appLabel: "Twelve")).title == "Twelve")
        #expect(try #require(plan(musicSession(title: "\u{202E}"), appLabel: "Tw\u{202E}elve")).title == "Twelve")
        #expect(try #require(plan(musicSession(title: ""), appLabel: nil)).title == nil)
        #expect(try #require(plan(musicSession(title: ""), appLabel: "\u{200B}")).title == nil)
    }

    // MARK: Position, duration, artwork

    @Test func thePositionIsCarriedForwardFromTheDump() throws {
        let card = try #require(plan(musicSession(positionMs: 10_000, updatedMs: 1_000), uptimeMs: 4_000))
        #expect(card.elapsedSeconds == 13)
    }

    @Test func aPausedPositionStandsStill() throws {
        let card = try #require(plan(
            musicSession(state: 3, positionMs: 10_000, updatedMs: 1_000, speed: 2), uptimeMs: 4_000))
        #expect(card.elapsedSeconds == 16)
        var state = mediaState(musicSession(positionMs: 10_000, updatedMs: 1_000), at: 100)
        state.update(session: musicSession(state: 2, positionMs: 10_000, updatedMs: 1_000), at: 101)
        #expect(NowPlayingPlan.make(state: state, mode: .media, now: 102)?.elapsedSeconds == 10)
    }

    @Test func theBridgeGivesADurationAndALiveStreamHasNone() throws {
        let known = try #require(plan(musicSession(durationMs: 180_000, source: .bridge)))
        #expect(known.durationSeconds == 180)
        #expect(!known.isLiveStream)
        let live = try #require(plan(musicSession(durationMs: -1, source: .bridge)))
        #expect(live.durationSeconds == nil)
        #expect(live.isLiveStream)
        let dump = try #require(plan(musicSession(durationMs: -1, source: .dump)))
        #expect(!dump.isLiveStream)
    }

    @Test func artworkIsTheAlbumArtElseTheAppsIcon() throws {
        #expect(try #require(plan(musicSession(artworkID: 7, source: .bridge))).artwork == .albumArt(id: 7))
        #expect(try #require(plan(musicSession())).artwork == .appIcon(package: "com.example.music"))
    }

    // MARK: The actions

    private func commands(_ actions: MediaActions, source: MediaSession.Source = .dump, duration: Int64 = -1)
        -> RemoteCommands
    {
        NowPlayingPlan.commands(for: musicSession(actions: actions, durationMs: duration, source: source))
    }

    @Test func eachActionTurnsItsCommandOn() {
        #expect(commands([]) == [])
        #expect(commands([.play]) == [.play, .togglePlayPause])
        #expect(commands([.pause]) == [.pause, .togglePlayPause])
        #expect(commands([.playPause]) == [.play, .pause, .togglePlayPause])
        #expect(commands([.play, .pause]) == [.play, .pause, .togglePlayPause])
        #expect(commands([.skipToNext]) == [.nextTrack])
        #expect(commands([.skipToPrevious]) == [.previousTrack])
        #expect(commands([.stop]) == [.stop])
        #expect(commands([.play, .pause, .skipToNext, .skipToPrevious]) ==
                [.play, .pause, .togglePlayPause, .nextTrack, .previousTrack])
    }

    @Test func fastForwardAndRewindAreSkipsForASessionWithNoNextOrPrevious() {
        #expect(commands([.fastForward, .rewind]) == [.skipForward, .skipBackward])
        #expect(commands([.fastForward]) == [.skipForward])
        #expect(commands([.rewind]) == [.skipBackward])
        #expect(commands([.fastForward, .rewind, .skipToNext]) == [.nextTrack])
        #expect(commands([.fastForward, .rewind, .skipToPrevious]) == [.previousTrack])
    }

    @Test func seekingNeedsTheBridge() {
        #expect(commands([.seekTo]) == [])
        #expect(commands([.seekTo], source: .bridge) == [.skipForward, .skipBackward])
        #expect(commands([.seekTo], source: .bridge, duration: 60_000) ==
                [.skipForward, .skipBackward, .changePlaybackPosition])
        #expect(commands([.seekTo, .skipToNext], source: .bridge, duration: 60_000) ==
                [.nextTrack, .changePlaybackPosition])
        #expect(commands([.seekTo, .fastForward], source: .dump, duration: 60_000) == [.skipForward])
    }

    @Test func bitsTheHostDoesNotNameChangeNothing() {
        #expect(commands(MediaActions(rawValue: ~UInt64(0x37F))) == [])
        #expect(commands(MediaActions(rawValue: UInt64.max)).contains(.play))
    }

    // MARK: A command and what it asks of Android

    private func op(_ command: RemoteCommand, _ session: MediaSession, sounding: Bool = true) -> AndroidMediaOp? {
        NowPlayingPlan.op(for: command, state: mediaState(session, sounding: sounding, at: 100), now: 100)
    }

    @Test func theToggleIsDecidedFromTheStateTheHostKnows() {
        let playing = musicSession(state: 3)
        let paused = musicSession(state: 2)
        #expect(op(.togglePlayPause, playing) == .pause)
        #expect(op(.togglePlayPause, paused) == .play)
        #expect(op(.togglePlayPause, musicSession(state: AndroidPlayback.buffering)) == .pause)
    }

    @Test func theToggleFollowsTheEffectiveStateAndOnlyAsksWhatIsOffered() {
        // A session that says it plays but no sound reaches the output is paused.
        let stuck = musicSession(state: 3)
        #expect(op(.togglePlayPause, stuck, sounding: false) == .play)
        #expect(op(.togglePlayPause, stuck) == .pause)
        // A paused session that offers only pause has nothing for the toggle.
        let pauseOnly = musicSession(state: 2, actions: [.pause])
        #expect(NowPlayingPlan.commands(for: pauseOnly).contains(.togglePlayPause))
        #expect(op(.togglePlayPause, pauseOnly) == nil)
        // A playing session that offers only play has nothing either.
        #expect(op(.togglePlayPause, musicSession(actions: [.play])) == nil)
        #expect(op(.togglePlayPause, musicSession(actions: [.play]), sounding: false) == .play)
    }

    @Test func aToggleThatFollowsAToggleDoesNotAskForTheSameThingFromAStaleState() {
        // The session plays; the first Toggle asks for the Pause, and the guest
        // has not said so yet when the second comes.
        var state = mediaState(musicSession(state: 3), sounding: true, at: 100)
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: state, now: 100) == .pause)
        state.commandSent(.pause, at: 100)
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: state, now: 100.4) == .play)
        state.commandSent(.play, at: 100.4)
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: state, now: 100.8) == .pause)
        // The card still says what the output says.
        let card = NowPlayingPlan.make(state: state, mode: .media, now: 100.8)
        #expect(card?.playback == .playing)
    }

    @Test func aToggleAfterAPlayThatTheGuestHasNotHeardYetPauses() {
        var state = mediaState(musicSession(state: 2), sounding: false, at: 100)
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: state, now: 100) == .play)
        state.commandSent(.play, at: 100)
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: state, now: 100.3) == .pause)
        // The guest answers that it plays, and the sound has not reached the
        // output: the Play still stands.
        state.update(session: musicSession(state: 3, title: "Tone 2"), at: 100.5)
        #expect(!state.isPlayingNow(at: 100.5))
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: state, now: 100.6) == .pause)
    }

    @Test func aToggleDecidesFromTheStateAgainOnceTheGuestSaysOtherwiseOrTheBoundPasses() {
        var state = mediaState(musicSession(state: 3), sounding: true, at: 100)
        state.commandSent(.pause, at: 100)
        // The guest paused, and the sound is still on the output for a while:
        // the Pause stands, and the Toggle is a Play.
        state.update(session: musicSession(state: 2), at: 100.4)
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: state, now: 100.5) == .play)
        // The person plays in Android's own app: the Pause is no longer what
        // the session will do.
        state.update(session: musicSession(state: 3, title: "Tone 2"), at: 101)
        state.apply(.outputStarted, at: 101)
        #expect(state.transport == nil)
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: state, now: 101.1) == .pause)
        // A command that nothing answers stands for its bound only.
        var unanswered = mediaState(musicSession(state: 3), sounding: true, at: 200)
        unanswered.commandSent(.pause, at: 200)
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: unanswered, now: 200 + MediaState.commandBound) == .play)
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: unanswered, now: 200 + MediaState.commandBound + 0.01) == .pause)
        // A read that returns what the host already held answers nothing.
        let held = musicSession(state: 3, source: .bridge, frame: 7)
        var reread = mediaState(held, sounding: true, at: 300)
        reread.commandSent(.pause, at: 300)
        reread.update(session: held, at: 301)
        #expect(NowPlayingPlan.op(for: .togglePlayPause, state: reread, now: 301.1) == .play)
    }

    @Test func onlyAPlayOrAPauseSaysWhatTheSessionWillDo() {
        var state = mediaState(musicSession(state: 3), sounding: true, at: 100)
        for op in [AndroidMediaOp.next, .previous, .fastForward, .rewind, .stop, .seek(positionMs: 5)] {
            state.commandSent(op, at: 100)
            #expect(state.transport == nil)
        }
        // A new guest run has no word of the last one's.
        state.commandSent(.pause, at: 100)
        state.quiesced(at: 101)
        #expect(state.transport == nil)
        state.commandSent(.pause, at: 102)
        state.reset()
        #expect(state.transport == nil)
    }

    @Test func aRelativeSkipIsResolvedAtTheTimeOfTheCommand() {
        let session = musicSession(
            actions: [.seekTo], positionMs: 100_000, updatedMs: 900_000, durationMs: 1_000_000, source: .bridge)
        var state = MediaState()
        state.update(session: session, uptimeMs: 1_000_000, at: 100)
        state.apply(.outputStarted, at: 100)
        // The position carried to the command: 100 s + 100 s, then 60 s later.
        #expect(NowPlayingPlan.op(for: .skipForward(seconds: 15), state: state, now: 100) == .seek(positionMs: 215_000))
        #expect(NowPlayingPlan.op(for: .skipForward(seconds: 15), state: state, now: 160) == .seek(positionMs: 275_000))
        #expect(NowPlayingPlan.op(for: .skipBackward(seconds: 15), state: state, now: 160) == .seek(positionMs: 245_000))
    }

    @Test func aSkipIsFromTheCurrentPositionOfAFrameThatStatesNoTime() throws {
        // Five minutes into a podcast whose frame said position zero when it
        // came: 15 seconds on is 5:15, not 0:15.
        let session = musicSession(
            actions: [.seekTo], positionMs: 0, updatedMs: 0, durationMs: 3_600_000, source: .bridge)
        var state = MediaState()
        state.update(session: session, at: 100)
        state.apply(.outputStarted, at: 100)
        #expect(NowPlayingPlan.op(for: .skipForward(seconds: 15), state: state, now: 400) == .seek(positionMs: 315_000))
        #expect(NowPlayingPlan.op(for: .skipBackward(seconds: 15), state: state, now: 400) == .seek(positionMs: 285_000))
        let card = try #require(NowPlayingPlan.make(state: state, mode: .media, now: 400))
        #expect(card.elapsedSeconds == 300)
    }

    @Test func aCommandTheSessionDoesNotOfferAsksNothing() {
        let onlyPlay = musicSession(actions: [.play])
        #expect(op(.pause, onlyPlay) == nil)
        #expect(op(.nextTrack, onlyPlay) == nil)
        #expect(op(.stop, onlyPlay) == nil)
        #expect(op(.changePlaybackPosition(seconds: 5), onlyPlay) == nil)
        #expect(op(.play, onlyPlay) == .play)
    }

    @Test func eachCommandMapsToItsOp() {
        let everything = musicSession(actions: [.play, .pause, .skipToNext, .skipToPrevious, .stop])
        #expect(op(.play, everything) == .play)
        #expect(op(.pause, everything) == .pause)
        #expect(op(.nextTrack, everything) == .next)
        #expect(op(.previousTrack, everything) == .previous)
        #expect(op(.stop, everything) == .stop)
    }

    @Test func aSkipIsTheFastForwardKeyOrASeekByTheInterval() {
        let keys = musicSession(actions: [.fastForward, .rewind])
        #expect(op(.skipForward(seconds: 15), keys) == .fastForward)
        #expect(op(.skipBackward(seconds: 15), keys) == .rewind)
        let seeks = musicSession(actions: [.seekTo], positionMs: 100_000, durationMs: 200_000, source: .bridge)
        #expect(op(.skipForward(seconds: 15), seeks) == .seek(positionMs: 115_000))
        #expect(op(.skipBackward(seconds: 15), seeks) == .seek(positionMs: 85_000))
        let near = musicSession(actions: [.seekTo], positionMs: 5_000, durationMs: 200_000, source: .bridge)
        #expect(op(.skipBackward(seconds: 15), near) == .seek(positionMs: 0))
        let end = musicSession(actions: [.seekTo], positionMs: 195_000, durationMs: 200_000, source: .bridge)
        #expect(op(.skipForward(seconds: 15), end) == .seek(positionMs: 200_000))
    }

    @Test func aSeekIsBoundedWhateverTheCommandAsks() {
        let session = musicSession(actions: [.seekTo], positionMs: 100_000, durationMs: 200_000, source: .bridge)
        #expect(op(.changePlaybackPosition(seconds: 50), session) == .seek(positionMs: 50_000))
        #expect(op(.changePlaybackPosition(seconds: -50), session) == .seek(positionMs: 0))
        #expect(op(.changePlaybackPosition(seconds: 1e30), session) == .seek(positionMs: 200_000))
        #expect(op(.changePlaybackPosition(seconds: .nan), session) == nil)
        #expect(op(.changePlaybackPosition(seconds: .infinity), session) == nil)
        #expect(op(.skipForward(seconds: .nan), session) == .seek(positionMs: 115_000))
        #expect(op(.skipForward(seconds: 1e30), session) == .seek(positionMs: 200_000))
        #expect(op(.skipForward(seconds: -3), session) == .seek(positionMs: 101_000))
    }

    @Test func theDumpKeywordsAreThoseOfTheShellCommand() {
        #expect(AndroidMediaOp.play.dispatchKeyword == "play")
        #expect(AndroidMediaOp.pause.dispatchKeyword == "pause")
        #expect(AndroidMediaOp.next.dispatchKeyword == "next")
        #expect(AndroidMediaOp.previous.dispatchKeyword == "previous")
        #expect(AndroidMediaOp.fastForward.dispatchKeyword == "fast-forward")
        #expect(AndroidMediaOp.rewind.dispatchKeyword == "rewind")
        #expect(AndroidMediaOp.stop.dispatchKeyword == "stop")
        #expect(AndroidMediaOp.seek(positionMs: 1).dispatchKeyword == nil)
    }

    // MARK: When the card looks again

    @Test func aCardThatSaysPlayingForAStoppedStreamLooksAgainWhenTheSoundWindowEnds() throws {
        var state = mediaState(musicSession(), at: 100)
        state.apply(.outputStopped, at: 101)
        let card = try #require(NowPlayingPlan.make(state: state, mode: .media, now: 102))
        #expect(card.playback == .playing)
        let delay = try #require(NowPlayingPlan.look(after: card, state: state, now: 102))
        #expect(abs(delay - 2.05) < 1e-9)
        // At that time the same state says paused: the look changes the card.
        let later = try #require(NowPlayingPlan.make(state: state, mode: .media, now: 102 + delay))
        #expect(later.playback == .paused)
    }

    @Test func aRunningStreamsCardWaitsOnNoTime() throws {
        let state = mediaState(musicSession(), at: 100)
        let card = try #require(NowPlayingPlan.make(state: state, mode: .media, now: 101))
        #expect(NowPlayingPlan.look(after: card, state: state, now: 101) == nil)
    }

    @Test func aPausedCardLooksAgainEveryMinuteAndNoCardNever() throws {
        var state = mediaState(musicSession(), at: 100)
        state.update(session: musicSession(state: 2), at: 101)
        state.apply(.outputStopped, at: 101)
        let card = try #require(NowPlayingPlan.make(state: state, mode: .media, now: 200))
        #expect(card.playback == .paused)
        #expect(NowPlayingPlan.look(after: card, state: state, now: 200) == 60)
        #expect(NowPlayingPlan.look(after: nil, state: state, now: 200) == nil)
    }
}
