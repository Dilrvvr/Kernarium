// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import GuestHostCore
import Testing
import UIKit
@testable import Andarium

/// The runtime's media passthrough is gated on the image: on one that cannot
/// pass Android's media through nothing of it exists (no reader, no card, no
/// commands), whatever the person chose; on one that can, a run makes them and
/// the run's end takes them away. The observers of iOS's calls and route
/// changes and of the guest's sound are not part of the passthrough: every run
/// has them, so that a call pauses a guest kept for a window or a task on any
/// image, and sound keeps a window at full speed.
@MainActor @Suite(.serialized)
struct LiveMediaGateTests {
    private struct Rig {
        let model: AppModel
        let runtime: LiveRuntime
    }

    /// Holds the runtime's run until the test lets it end.
    private nonisolated final class RunGate: @unchecked Sendable {
        private let semaphore = DispatchSemaphore(value: 0)
        func hold() { semaphore.wait() }
        func release() { semaphore.signal() }
    }

    private func until(_ seconds: Double = 10, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while !condition() && ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(20)) }
        return condition()
    }

    private final class NeverRead: MediaSource, @unchecked Sendable {
        func read() async throws -> MediaReading { MediaReading(outcome: .session(nil)) }
        func send(_ op: AndroidMediaOp, to package: String) async throws -> MediaSendResult { .sent }
    }

    /// An application model on a real runtime over empty storage.
    private func rig(
        background: BackgroundMode = .media, modes: BackgroundModeAvailability? = nil, pictureInPicture: Bool = false
    ) throws -> Rig {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity,
            releaseDirectory: systemDirectory)
        var host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 41_000_000_000)
        host.supportsPictureInPicture = pictureInPicture
        var guest = Guest.fresh(on: host)
        guest.background = background
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        // The rows run with the modes as a launch has them unless it turns
        // them off; the rows of the modes off say so.
        if let modes { model.backgroundModes = modes }
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")))
        model.driver = runtime
        return Rig(model: model, runtime: runtime)
    }

    /// What the host knows of Android's media changes through `mediaChanged`, which has the mix decided again.
    @Test func aChangeOfTheMediaDecidesTheMixAgain() throws {
        let rig = try rig()
        let driver = StubDriver(plan: nil)
        rig.model.driver = driver
        rig.model.voiceOverRunning = { true }
        let talkBack = ScreenReader.services[0]
        let reader = rig.model.session.reader
        reader.apply(
            read: ScreenReaderState(installedService: talkBack, enabledServices: [talkBack]), reader.beginRead())
        #expect(reader.isOn && driver.outputMixes.isEmpty)
        rig.runtime.mediaChanged()
        #expect(driver.outputMixes == [.on])
        driver.androidMediaPlays = true
        rig.runtime.mediaChanged()
        #expect(driver.outputMixes == [.on, .offNow])
    }

    /// The runtime is given the mix as its number (`KERNARIUM_RUNTIME_AUDIO_MIX_*`).
    @Test func theMixValuesAreTheRuntimes() {
        #expect(AudioOutputMix.off.rawValue == Int(KERNARIUM_RUNTIME_AUDIO_MIX_OFF))
        #expect(AudioOutputMix.on.rawValue == Int(KERNARIUM_RUNTIME_AUDIO_MIX_ON))
        #expect(AudioOutputMix.offNow.rawValue == Int(KERNARIUM_RUNTIME_AUDIO_MIX_OFF_NOW))
    }

    @Test func anImageWithoutTheMediaBridgeMakesNothingWhateverThePersonChose() throws {
        let rig = try rig(background: .media)
        var asked = 0
        rig.runtime.makeMediaSource = { _ in
            asked += 1
            return NeverRead()
        }
        #expect(!rig.model.mediaPassthroughOffered)
        #expect(rig.runtime.effectiveBackgroundMode == .pause)
        rig.runtime.beginMedia()
        #expect(asked == 0)
        #expect(!rig.runtime.media.active)
        #expect(rig.runtime.media.channel == nil)
        #expect(rig.runtime.media.nowPlaying == nil)
        // The calls, the route and the sound are heard all the same, once for
        // the run.
        let heard = try #require(rig.runtime.media.session)
        let sound = try #require(rig.runtime.media.audio)
        rig.runtime.beginMedia()
        #expect(rig.runtime.media.session === heard)
        #expect(rig.runtime.media.audio === sound)
        // Nothing of the passthrough to take away; the observers go with the run.
        rig.runtime.endMedia()
        #expect(!rig.runtime.media.active)
        #expect(rig.runtime.media.session == nil && rig.runtime.media.audio == nil)
    }

    /// The key bar's slide on Volume sends its steps at once while something plays: what the runtime says at the
    /// question, on every image and whether or not the output was observed, of whether a sound was heard in the last
    /// half second, and the media session where the output runs unheard.
    @Test func somethingPlaysIsWhatWasHeardAtTheQuestionAndTheSessionsWord() throws {
        let rig = try rig(background: .pause)
        var state: (stream: Int32, silence: Int32)?
        var heard = false
        var windows: [Duration] = []
        rig.runtime.media.audioState = { state }
        rig.runtime.media.audioHeard = {
            windows.append($0)
            return heard
        }
        rig.runtime.pause.guestDidStart()
        // As the session screen's keys ask it.
        let keys = SessionView.actions(of: rig.model)
        let asked = { (stream: Int, sounded: Bool) -> Bool in
            state = (Int32(stream), Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND))
            heard = sounded
            #expect(keys.androidPlays() == rig.runtime.androidPlays)
            return rig.runtime.androidPlays
        }
        // No runtime to say: not known.
        #expect(!rig.runtime.androidPlays && !keys.androidPlays())
        #expect(asked(KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED, true))
        // The output runs on for seconds after its last sound, as after a pause or a notification.
        #expect(!asked(KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED, false))
        #expect(!asked(KERNARIUM_RUNTIME_AUDIO_EVENT_STOPPED, false))
        #expect(!asked(KERNARIUM_RUNTIME_AUDIO_EVENT_RELEASED, false))
        // A sound heard just now counts though the output stopped since.
        #expect(asked(KERNARIUM_RUNTIME_AUDIO_EVENT_STOPPED, true))
        // A player at volume 0 is heard by nothing, and its session says it plays.
        let session = MediaSession(
            package: "com.example.music", state: AndroidPlayback.playing, positionMs: 1_000, speed: 1,
            updatedMs: 0, actions: [.play, .pause], usage: 1, playbackType: MediaSession.localPlayback,
            title: "Tone", artist: "Probe", album: "Album", durationMs: -1, artworkID: nil, source: .dump)
        rig.runtime.pause.mediaSessionDidChange(session, uptimeMs: nil, guestRun: rig.runtime.pause.guestRun)
        #expect(asked(KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED, false))
        // A session alone does not: the output went to standby.
        #expect(!asked(KERNARIUM_RUNTIME_AUDIO_EVENT_RELEASED, false))
        #expect(!windows.isEmpty && windows.allSatisfy { $0 == .milliseconds(500) })
    }

    @Test func theSoundOfAGuestWithNoReaderReachesThePolicyAndRestartsWithTheGuest() throws {
        let rig = try rig(background: .pictureInPicture)
        var state: (stream: Int32, silence: Int32)? = (
            Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_RELEASED), Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND)
        )
        rig.runtime.media.audioState = { state }
        rig.runtime.pause.guestDidStart()
        rig.runtime.beginMedia()
        #expect(!rig.runtime.media.active && rig.runtime.media.audio != nil)
        #expect(rig.runtime.pause.mediaState.output.stream == .idle)
        state = (Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED), Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND))
        rig.runtime.media.audio?.sync()
        #expect(rig.runtime.pause.mediaState.output.stream == .running)
        // The new kernel starts with nothing of what the old one's output was:
        // the policy forgets it, and hears the output's state as it is.
        state = (Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_RELEASED), Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND))
        rig.runtime.guestRestartedMedia()
        #expect(rig.runtime.pause.mediaState.output.stream == .idle)
        rig.runtime.endMedia()
        #expect(rig.runtime.media.audio == nil)
    }

    @Test func anImageThatPassesMediaThroughMakesTheReaderTheObserversAndTheCard() throws {
        let rig = try rig(background: .media)
        rig.model.mediaPassthroughOffered = true
        rig.runtime.makeMediaSource = { _ in NeverRead() }
        #expect(rig.runtime.effectiveBackgroundMode == .media)
        rig.runtime.beginMedia()
        #expect(rig.runtime.media.active)
        #expect(rig.runtime.media.channel != nil && rig.runtime.media.audio != nil)
        #expect(rig.runtime.media.session != nil && rig.runtime.media.nowPlaying != nil)
        // A second begin does not make a second set.
        let channel = rig.runtime.media.channel
        rig.runtime.beginMedia()
        #expect(rig.runtime.media.channel === channel)
        rig.runtime.endMedia()
        #expect(!rig.runtime.media.active)
        #expect(rig.runtime.media.channel == nil && rig.runtime.media.audio == nil && rig.runtime.media.session == nil)
    }

    @Test func aPersonWhoChosePauseGetsPauseOnAnImageThatCouldDoMore() throws {
        let rig = try rig(background: .pause)
        rig.model.mediaPassthroughOffered = true
        #expect(rig.runtime.effectiveBackgroundMode == .pause)
    }

    @Test func aModeTheDeviceDoesNotOfferIsInForceAsPause() throws {
        let rig = try rig(background: .pictureInPicture)
        rig.model.mediaPassthroughOffered = true
        #expect(rig.runtime.effectiveBackgroundMode == .pause)
    }

    /// A launch can turn the modes off: a guest that
    /// stores each of the three choices has Pause in force on an image that
    /// passes media through and a device that shows a window, and Now Playing
    /// shows no card for the media that plays. The window is the next row's,
    /// which runs with a run active. The edge that pauses the guest is
    /// `PauseMediaEdgeTests`', over the same mode the runtime hands the
    /// controller (`LiveRuntime.effectiveBackgroundMode`).
    @Test func withTheModesOffAGuestThatStoresAnyChoiceHasPauseInForceAndShowsNoCard() throws {
        for stored in BackgroundMode.allCases {
            let rig = try rig(background: stored, modes: .off, pictureInPicture: true)
            rig.model.mediaPassthroughOffered = true
            rig.runtime.makeMediaSource = { _ in NeverRead() }
            #expect(rig.model.backgroundModeInForce == .pause, "\(stored)")
            #expect(rig.runtime.effectiveBackgroundMode == .pause, "\(stored)")
            rig.runtime.pause.guestDidStart()
            rig.runtime.beginMedia()
            // Android plays, and its sound reaches the output.
            let session = MediaSession(
                package: "com.example.music", state: AndroidPlayback.playing, positionMs: 1_000, speed: 1,
                updatedMs: 0, actions: [.play, .pause, .skipToNext], usage: 1, playbackType: MediaSession.localPlayback,
                title: "Tone", artist: "Probe", album: "Album", durationMs: -1, artworkID: nil, source: .dump)
            rig.runtime.pause.mediaSessionDidChange(session, uptimeMs: nil, guestRun: rig.runtime.pause.guestRun)
            rig.runtime.pause.audioEvent(.outputStarted)
            rig.runtime.updateNowPlaying()
            #expect(rig.runtime.media.nowPlaying?.current == nil, "\(stored): a card is shown")
            #expect(rig.runtime.pause.mediaState.session?.isPlaying == true, "\(stored)")
            rig.runtime.endMedia()
        }
    }

    /// The window of a run is wanted by the mode in force, which the modes
    /// off make Pause whatever the guest stores: with a run active, a stored
    /// Picture in Picture choice, a device that shows a window and a system
    /// that can, the window is not wanted and none is armed, and the
    /// availability alone, turned on, makes it wanted and armed. (A run that
    /// is not active wants no window whatever the mode, which says nothing of
    /// what the mode is.)
    @Test func withTheModesOffAnActiveRunWithAStoredPictureInPictureChoiceWantsNoWindow() async throws {
        let rig = try rig(background: .pictureInPicture, modes: .off, pictureInPicture: true)
        rig.model.mediaPassthroughOffered = true
        let gate = RunGate()
        rig.runtime.prepareFilesOverride = { _ in }
        rig.runtime.guestRunOverride = {
            gate.hold()
            return 0
        }
        defer { gate.release() }
        let window = rig.runtime.background.window
        // The window is armed only where the system can show one, and the
        // Simulator's iPhone cannot: the test says it can.
        window.supported = { true }
        rig.model.start(.normal)
        let view = GuestMetalView(frame: .zero, device: nil)
        rig.runtime.viewDidLayout(
            view, GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
        try #require(await until { rig.runtime.runActive }, "the run never started")

        #expect(rig.model.guest?.background == .pictureInPicture)
        #expect(rig.model.host.supportsPictureInPicture)
        #expect(rig.runtime.effectiveBackgroundMode == .pause)
        #expect(!rig.runtime.windowWanted)
        #expect(window.currentController == nil, "a window is armed with the modes off")

        // Only the availability changes: the choice, the device, the system and
        // the run stay as they are.
        rig.model.backgroundModes = .on
        #expect(rig.runtime.effectiveBackgroundMode == .pictureInPicture)
        #expect(rig.runtime.windowWanted)
        rig.runtime.background.modeChanged()
        #expect(window.currentController != nil, "the window is not armed with the modes on")
    }

    @Test func byDefaultTheModeInForceIsTheStoredOneWhereItWorks() throws {
        for stored in BackgroundMode.allCases {
            let rig = try rig(background: stored, pictureInPicture: true)
            #expect(rig.model.backgroundModes == .on)
            rig.model.mediaPassthroughOffered = true
            #expect(rig.runtime.effectiveBackgroundMode == stored, "\(stored)")
        }
    }
}
