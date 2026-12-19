// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// The clipboard follows whether the guest can be asked (`ClipboardSync.follow`): a real `PauseController` over
/// fakes of what it carries out, whose media transitions in the background do not pass the foreground callback, and
/// a real bridge over the fake connection. The rows call no `setGuestPaused` of their own.
@MainActor
private final class PauseFake: PauseEffects, MediaBackgroundEffects {
    var display: Bool? = true
    /// The resume the controller asked for, which the test lets return.
    var pendingResume: (@MainActor () -> Void)?

    func holdGuestGPU() {}
    func releaseGuestGPU() {}
    func flushGuest(until deadline: DispatchTime?) {}
    func quiesceGuest(reason: String, until deadline: DispatchTime?) {}
    func settleHostForTermination(until deadline: DispatchTime?) {}
    func resumeGuest(finished: @escaping @MainActor () -> Void) { pendingResume = finished }
    func suspendGuestResident(reason: String, finished: @escaping @MainActor () -> Void) { finished() }
    func guestProcessorTime() async -> UInt64? { 5 }

    func armGuestGPUHold(after seconds: TimeInterval) {}
    func holdGuestGPUWhenIdle(quiet: TimeInterval) {}
    var guestDisplayActive: Bool? { display }
    func pressPowerKey() { display = !(display ?? true) }
    func waitForGuestDisplayOff(until deadline: DispatchTime) -> Bool { display == false }
    func setPageCacheTrimming(_ enabled: Bool) {}
    func setBackgroundThrottle(_ enabled: Bool) {}
    func setBackgroundBoost(_ raised: Bool) {}
    func setMicrophoneClosed(_ closed: Bool) {}
    func setAudioBackground(_ mode: AudioBackground) {}
    func setMediaSessionPaused(_ paused: Bool) {}
    func stopPictureInPicture() {}
    func dispatchMedia(_ op: AndroidMediaOp, package: String) {}
}

@MainActor
private final class TimerHandle: PauseTimerHandle {
    var cancelled = false
    func cancel() { cancelled = true }
}

/// The controller's timers, which run when the test moves time.
@MainActor
private final class PauseClock: PauseTimers {
    private struct Entry {
        var due: Double
        var action: @MainActor () -> Void
        var handle: TimerHandle
    }
    var now = 1_000.0
    private var entries: [Entry] = []

    func schedule(after seconds: TimeInterval, _ action: @escaping @MainActor () -> Void) -> any PauseTimerHandle {
        let handle = TimerHandle()
        entries.append(Entry(due: now + seconds, action: action, handle: handle))
        return handle
    }

    func keepScheduled(named name: String) -> any PauseTimerHandle { TimerHandle() }

    func advance(by seconds: Double) {
        let target = now + seconds
        while let next = entries.filter({ !$0.handle.cancelled && $0.due <= target }).min(by: { $0.due < $1.due }) {
            now = max(now, next.due)
            entries.removeAll { $0.handle === next.handle }
            next.action()
        }
        now = target
    }
}

@MainActor
private struct Rig {
    let sync = SyncRig()
    let effects = PauseFake()
    let timers = PauseClock()
    let controller: PauseController
    private let directory: URL

    init() throws {
        directory = FileManager.default.temporaryDirectory.appendingPathComponent("clipboard-pause-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let timers = timers
        controller = PauseController(
            effects: effects, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")),
            spaceWait: { _ in },
            media: MediaBackground(
                effects: effects, timers: timers, mode: { .media }, run: { MediaRunConditions() },
                now: { timers.now }))
        controller.guestDidStart()
        // The run's own order: the bridge follows once it is made.
        sync.boot()
        sync.sync.didBecomeActive()
        sync.sync.follow(controller)
    }

    func cleanUp() { try? FileManager.default.removeItem(at: directory) }

    func session(_ state: Int = AndroidPlayback.playing) -> MediaSession {
        MediaSession(
            package: "com.example.music", state: state, positionMs: 1_000, actions: [.play, .pause], title: "Tone",
            artist: "Probe")
    }

    /// Android plays and its sound reaches the output.
    func play() {
        controller.mediaSessionDidChange(session(), uptimeMs: nil, guestRun: controller.guestRun)
        controller.audioEvent(.outputStarted)
    }

    func pauseMedia() {
        controller.mediaSessionDidChange(session(AndroidPlayback.paused), uptimeMs: nil, guestRun: controller.guestRun)
    }

    /// The lock screen's Play: the guest wakes behind the screen and its resume finishes. The application stays
    /// in the background, so no foreground callback runs.
    func lockScreenPlay() {
        controller.remoteCommand(.play)
        effects.pendingResume?()
        effects.pendingResume = nil
    }
}

@MainActor
@Suite(.serialized)
struct ClipboardPauseFollowTests {
    @Test func aLeaveWithPausedMediaAndAPendingRetryRetriesAtOnceWhenTheLockScreenPlayWakesTheGuest() throws {
        let rig = try Rig()
        defer { rig.cleanUp() }
        #expect(rig.sync.sync.host.currentLink == .backoff)
        rig.play()
        rig.pauseMedia()
        rig.controller.didEnterBackground()
        #expect(!rig.controller.guestCanBeAsked, "media paused at the edge: the guest is paused with it")
        #expect(rig.sync.link.pauses.last == true, "the clipboard is told at the edge")
        rig.sync.wait(60_000)
        #expect(rig.sync.link.opens == 0, "no attempt is made against a paused guest")
        rig.lockScreenPlay()
        #expect(rig.controller.guestCanBeAsked && !rig.controller.guestIsAwake, "awake behind the screen only")
        #expect(rig.sync.link.pauses.last == false, "the clipboard is told at the wake, with no foreground edge")
        #expect(rig.sync.link.opens == 1, "the retry that waited is made at once")
        rig.sync.wait(30_000)
        #expect(rig.sync.link.opens == 1, "once")
    }

    @Test func aLeaveWhileMusicPlaysPausesTheClipboardWhenTheMediaGraceEndsAndAWakeResumesIt() throws {
        let rig = try Rig()
        defer { rig.cleanUp() }
        // A connection whose MARK is out and not answered.
        rig.sync.sync.gateResponderChanged(true)
        rig.sync.guest.holdEchoes = true
        rig.sync.connect()
        #expect(rig.sync.sync.host.currentLink == .open && rig.sync.sync.host.currentPhase == .syncing(1))
        rig.play()
        rig.controller.didEnterBackground()
        #expect(rig.controller.guestCanBeAsked, "kept running for the music")
        #expect(rig.sync.link.pauses.isEmpty || rig.sync.link.pauses.last == false)
        // The music stops: ten seconds on, the guest is paused.
        rig.pauseMedia()
        rig.timers.advance(by: 11)
        #expect(!rig.controller.guestCanBeAsked)
        #expect(rig.sync.link.pauses.last == true, "the clipboard is told when the grace ends")
        let closes = rig.sync.link.closes
        rig.sync.wait(60_000)
        #expect(
            rig.sync.sync.host.currentLink == .open && rig.sync.link.closes == closes,
            "the MARK's deadline did not run against a guest that cannot answer")
        rig.lockScreenPlay()
        rig.sync.pump()
        #expect(rig.sync.link.pauses.last == false)
        #expect(rig.sync.guest.markNs == [1, 2], "one retry at the wake")
        for frame in rig.sync.guest.releaseEchoes() { rig.sync.sync.linkEvent(.frame(frame)) }
        rig.sync.pump()
        #expect(rig.sync.sync.host.currentLink == .open && rig.sync.sync.host.currentPhase == .live)
    }

    @Test func aLeaveAndAReturnStillPauseAndResumeTheClipboardThroughTheOneObserver() throws {
        let rig = try Rig()
        defer { rig.cleanUp() }
        rig.controller.didEnterBackground()
        #expect(rig.sync.link.pauses.last == true)
        rig.sync.wait(60_000)
        #expect(rig.sync.link.opens == 0)
        rig.controller.willEnterForeground()
        #expect(rig.sync.link.opens == 0, "the resume is under way: the guest cannot be asked yet")
        rig.effects.pendingResume?()
        #expect(rig.sync.link.pauses.last == false)
        #expect(rig.sync.link.opens == 1, "the retry is made at once when the guest is awake")
    }

    @Test func aBridgeThatStartsFollowingTakesTheValueAtOnceAndIsToldAfter() throws {
        let rig = try Rig()
        defer { rig.cleanUp() }
        rig.controller.guestDidEnd()
        // The next run's bridge, made while the guest cannot be asked.
        let next = rig.sync.makeSync()
        let pauses = rig.sync.link.pauses.count
        next.follow(rig.controller)
        #expect(rig.sync.link.pauses.count == pauses + 1 && rig.sync.link.pauses.last == true, "read at once")
        rig.controller.guestDidStart()
        #expect(rig.sync.link.pauses.last == false, "told when it changes")
    }
}
