// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import GuestHostCore
import UIKit

/// What the policy reads of the run and of the person's choice. It is made
/// before the runtime it reads, which fills it in.
@MainActor
final class LiveMediaSettings {
    var mode: () -> BackgroundMode = { .pause }
    var run: () -> MediaRunConditions = { MediaRunConditions(booted: false) }
}

/// What the runtime keeps while Android's media is passed through: the one
/// guest run's reader, observers and card, which exist only for an image that
/// offers the passthrough. A build without background modes
/// (`NO_BACKGROUND_MODES`) keeps only the effects: nothing observes the
/// guest's sound or the audio session for a policy that never keeps a guest
/// behind the screen.
@MainActor
final class LiveMedia {
    var effects: LiveMediaEffects?
    /// Where the output's state is read from: the runtime, unless a test says
    /// otherwise.
    var audioState: @MainActor () -> (stream: Int32, silence: Int32)? = LiveMedia.runtimeAudioState
    /// Whether the guest gave its sound output something audible within the last `window`: the runtime's answer,
    /// unless a test says otherwise.
    var audioHeard: @MainActor (_ window: Duration) -> Bool = LiveMedia.runtimeAudioHeard

    static func runtimeAudioState() -> (stream: Int32, silence: Int32)? {
        var stream: Int32 = 0
        var silence: Int32 = 0
        guard kernarium_runtime_loader_audio_activity(&stream, &silence) == 0 else { return nil }
        return (stream, silence)
    }

    static func runtimeAudioHeard(within window: Duration) -> Bool {
        kernarium_runtime_loader_audio_heard(UInt32(window / .milliseconds(1))) == 1
    }

    #if !NO_BACKGROUND_MODES
    var audio: AudioActivityBridge?
    var session: AudioSessionObserver?
    var channel: MediaChannel?
    /// The card and the commands belong to the process: iOS keeps the handlers
    /// it was given, so one center serves every run.
    var nowPlaying: NowPlayingCenter?
    /// Writes a guest kept behind its screen back every minute.
    let minute = MediaMinuteSync()
    /// Looks at a paused card again, which expires by itself.
    var cardTimer: (any PauseTimerHandle)?
    var active = false
    /// How often a guest kept behind its screen is written back.
    nonisolated static let syncInterval: Duration = .seconds(60)
    #endif
}

#if !NO_BACKGROUND_MODES
/// The minute's write-back of a guest kept behind its screen, for the run that
/// began it: a run that ended or restarted takes its minute with it, and the
/// next `update` of the run that stands begins another.
@MainActor
final class MediaMinuteSync {
    private var task: Task<Void, Never>?
    private var run: Int?
    private let interval: Duration

    init(interval: Duration = LiveMedia.syncInterval) {
        self.interval = interval
    }

    /// Begins the minute of `run` while the guest is `kept` and none of this
    /// run's is under way; ends the one that is not wanted or is of an earlier
    /// run. `owns` says whether a run still stands, and `tick` writes back.
    func update(
        kept: Bool, run: Int, owns: @escaping @Sendable (Int) -> Bool, tick: @escaping @MainActor () -> Void
    ) {
        guard kept else {
            stop()
            return
        }
        if task != nil, self.run == run { return }
        task?.cancel()
        self.run = run
        let interval = interval
        task = Task { @MainActor in
            while !Task.isCancelled {
                try? await Task.sleep(for: interval)
                // A run that ended takes its minute with it.
                guard !Task.isCancelled, owns(run) else { return }
                tick()
            }
        }
    }

    func stop() {
        task?.cancel()
        task = nil
        run = nil
    }

    var isRunning: Bool { task != nil }
}
#endif

extension LiveRuntime {
    /// The mode in force: the person's choice where it works on this image,
    /// Pause where it does not.
    var effectiveBackgroundMode: BackgroundMode {
        guard let model else { return .pause }
        return model.backgroundOffer.effective(model.guest?.background ?? .default)
    }

    /// Whether something plays in Android now (`KeyBarSlidePacer.somethingPlays`): what the runtime says at this
    /// moment of the guest's sound output and of what was heard, and the media session as last read. False where
    /// the runtime cannot say.
    var androidPlays: Bool {
        guard let output = media.audioState() else { return false }
        return KeyBarSlidePacer.somethingPlays(
            outputRuns: output.stream == Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED),
            heard: media.audioHeard(KeyBarSlidePacer.heardWindow),
            sessionPlays: pause.mediaState.session?.isPlaying == true)
    }

    /// What the run is doing, for the rule's first condition.
    var mediaRunConditions: MediaRunConditions {
        MediaRunConditions(
            normalRun: normalRun, booted: reachedBootCompleted, stopping: userStopped, pausedForSpace: false,
            shuttingDown: shuttingDown)
    }

    // MARK: A run

    /// A guest starts. On an image that passes media through, the media channel
    /// and the card begin with it; on every other image nothing of those
    /// exists, and the guest pauses at the edge as it always has unless a window
    /// keeps it. iOS's interruptions and route changes, and the guest's sound,
    /// are observed on every image (`beginSessionObserver`,
    /// `beginSoundObserver`): a window that is kept for a guest that plays
    /// needs the sound whether or not the image has a reader. A build without
    /// background modes has no window and no reader: it observes neither (the
    /// sound that plays in front is the output's own, and the policy has no
    /// use for what the output says of it), and the run still owns the work it
    /// asks of the runtime.
    func beginMedia() {
        #if NO_BACKGROUND_MODES
        pauseEffects.owner.advance()
        #else
        beginSessionObserver()
        // After the channel, where there is one, so that it hears what the
        // output already is.
        defer { beginSoundObserver() }
        guard let model, model.mediaPassthroughOffered, !media.active,
            let source = makeMediaSource(operations)
        else { return }
        media.active = true
        pauseEffects.owner.advance()
        let center =
            media.nowPlaying
            ?? NowPlayingCenter(
                sink: SystemNowPlayingInfo(), surface: SystemRemoteCommands(),
                apps: StoredMediaApps(store: { [weak model] in model?.androidApps.store }), timers: LivePauseTimers(),
                handler: { [weak self] command, card in self?.pause.remoteCommand(command, for: card) })
        center.refresh = { [weak self] in self?.updateNowPlaying() }
        media.nowPlaying = center
        // The pictures of the source, where it has any, for the card.
        center.albumArt = source as? any AlbumArtLookup
        let channel = MediaChannel(source: source, pause: pause, timers: LivePauseTimers())
        media.channel = channel
        media.effects?.dispatch = { [weak channel] op, package in channel?.send(op, to: package) }
        #endif
    }

    #if !NO_BACKGROUND_MODES
    /// The guest's sound, as the runtime reports it, reaches the policy (and
    /// the reader's channel where there is one) on every image.
    private func beginSoundObserver() {
        guard media.audio == nil else { return }
        let audio = AudioActivityBridge(query: media.audioState) { [weak self] event in
            self?.pause.audioEvent(event)
            self?.media.channel?.audio(event)
        }
        media.audio = audio
        audio.install()
    }

    /// iOS's interruptions and route changes reach the policy on every image,
    /// whether or not it has a reader: a call pauses a guest kept for a window
    /// whatever the guest says of its media.
    private func beginSessionObserver() {
        guard media.session == nil else { return }
        let session = AudioSessionObserver { [weak self] event in self?.pause.audioEvent(event) }
        media.session = session
        session.start()
    }
    #endif

    /// The run ended: what it showed goes, and what it held.
    func endMedia() {
        #if NO_BACKGROUND_MODES
        pauseEffects.owner.advance()
        #else
        media.session?.stop()
        media.session = nil
        media.audio?.uninstall()
        media.audio = nil
        guard media.active else { return }
        media.active = false
        // Work still waiting on the runtime's queue was asked for this run.
        pauseEffects.owner.advance()
        media.channel?.reset()
        media.channel = nil
        media.effects?.dispatch = { _, _ in }
        media.nowPlaying?.clear()
        media.nowPlaying?.albumArt = nil
        media.minute.stop()
        media.cardTimer?.cancel()
        media.cardTimer = nil
        #endif
    }

    /// The guest restarted itself and its new kernel is up: nothing of what the
    /// host knew of the old one's sound or media holds, on an image with no
    /// reader as on one with.
    func guestRestartedMedia() {
        pauseEffects.owner.advance()
        pause.guestDidRestart()
        #if !NO_BACKGROUND_MODES
        media.channel?.reset()
        media.audio?.reset()
        media.audio?.sync()
        #endif
    }

    // MARK: What the host shows

    /// What the host knows of the media, or the phase, changed: the card and
    /// the commands follow, and so does the minute's write-back.
    func mediaChanged() {
        #if !NO_BACKGROUND_MODES
        updateNowPlaying()
        updateMediaSync()
        #endif
        model?.updateOutputMix()
        updateSpaceWatch()
    }

    #if !NO_BACKGROUND_MODES
    /// Shows the card the plan decides, and looks at it again when it ages: a
    /// paused card goes ten minutes after the media last played.
    func updateNowPlaying() {
        guard media.active, let center = media.nowPlaying else { return }
        let now = MonotonicClock.continuousSeconds()
        let state = pause.mediaState
        let plan = NowPlayingPlan.make(
            state: state, mode: effectiveBackgroundMode, now: now,
            appLabel: center.appLabel(for: state.session?.package))
        center.show(plan, now: now, run: pause.guestRun)
        media.cardTimer?.cancel()
        media.cardTimer = nil
        // The card looks again when it may change with no input: a stream that
        // stopped says playing for its sound window, and a paused card ages out.
        if let delay = NowPlayingPlan.look(after: plan, state: state, now: now) {
            media.cardTimer = LivePauseTimers().schedule(after: delay) { [weak self] in
                self?.media.cardTimer = nil
                self?.updateNowPlaying()
            }
        }
    }

    /// While the guest is kept running behind its screen, its storage is
    /// written back every minute: iOS may end the application without a word,
    /// and a write-back at the edge alone would be all that is on disk.
    private func updateMediaSync() {
        let owner = pauseEffects.owner
        media.minute.update(
            kept: pause.keepsGuestRunning, run: owner.current, owns: { owner.owns($0) },
            tick: { [weak self] in
                guard let self, pause.keepsGuestRunning else { return }
                pauseEffects.syncGuest(reason: "media")
            })
    }

    /// iOS is short of memory: a guest kept behind its screen has what it
    /// wrote on disk before iOS ends the application.
    func memoryWarning() {
        guard pause.keepsGuestRunning else { return }
        pauseEffects.syncGuest(reason: "memory warning")
    }
    #endif
}
