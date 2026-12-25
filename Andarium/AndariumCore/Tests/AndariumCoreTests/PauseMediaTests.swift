// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// MARK: Fakes

/// One record of every call the controller makes on the effects, in order.
@MainActor
private final class Log {
    var calls: [String] = []
    /// The throttle and the vCPU raise in the order they were asked, with the
    /// quiesce that must come after the end of both.
    var lift: [String] = []
}

@MainActor
private final class PauseFake: PauseEffects {
    let log: Log
    var pendingResume: (@MainActor () -> Void)?
    var resumesAtOnce = false
    var flushDeadlines: [DispatchTime?] = []
    var quiesceDeadlines: [DispatchTime?] = []
    var readings: [UInt64?] = [5, 5]
    private var reads = 0

    init(_ log: Log) { self.log = log }

    func holdGuestGPU() { log.calls.append("hold") }
    func releaseGuestGPU() { log.calls.append("release") }
    func flushGuest(until deadline: DispatchTime?) {
        log.calls.append(deadline == nil ? "flush" : "flush-wait")
        flushDeadlines.append(deadline)
    }
    func quiesceGuest(reason: String, until deadline: DispatchTime?) {
        log.calls.append("quiesce(\(reason),\(deadline == nil ? "nowait" : "wait"))")
        log.lift.append("quiesce")
        quiesceDeadlines.append(deadline)
    }
    func settleHostForTermination(until deadline: DispatchTime?) {
        log.calls.append("settle-host(\(deadline == nil ? "nowait" : "wait"))")
    }
    func resumeGuest(finished: @escaping @MainActor () -> Void) {
        log.calls.append("resume")
        pendingResume = finished
        if resumesAtOnce { finished() }
    }
    func suspendGuestResident(reason: String, finished: @escaping @MainActor () -> Void) {
        log.calls.append("suspend(\(reason),resident)")
        finished()
    }
    func guestProcessorTime() async -> UInt64? {
        defer { reads += 1 }
        return readings[min(reads, readings.count - 1)]
    }
}

@MainActor
private final class MediaFake: MediaBackgroundEffects {
    let log: Log
    var display: Bool? = true
    /// False for a runtime that cannot say whether the display is on.
    var readable = true
    var armed: [TimeInterval] = []
    var waitDeadlines: [DispatchTime] = []
    var onWait: (() -> Void)?

    init(_ log: Log) { self.log = log }

    func armGuestGPUHold(after seconds: TimeInterval) {
        armed.append(seconds)
        log.calls.append("arm-hold(\(seconds))")
    }
    /// Every quiet time a hold was asked to wait for, in order.
    var idleHolds: [TimeInterval] = []
    func holdGuestGPUWhenIdle(quiet: TimeInterval) {
        idleHolds.append(quiet)
        log.calls.append("hold-when-idle(\(quiet))")
    }
    var guestDisplayActive: Bool? { readable ? display : nil }
    func pressPowerKey() {
        log.calls.append("power-key")
        display = !(display ?? true)
    }
    func waitForGuestDisplayOff(until deadline: DispatchTime) -> Bool {
        log.calls.append("wait-display-off")
        waitDeadlines.append(deadline)
        onWait?()
        return display == false
    }
    func setPageCacheTrimming(_ enabled: Bool) { log.calls.append("trim(\(enabled))") }
    func setBackgroundThrottle(_ enabled: Bool) {
        log.calls.append("throttle(\(enabled))")
        log.lift.append("throttle(\(enabled))")
    }
    func setBackgroundBoost(_ raised: Bool) { log.lift.append("boost(\(raised))") }
    func setMicrophoneClosed(_ closed: Bool) { log.calls.append(closed ? "mic(closed)" : "mic(open)") }
    func setAudioBackground(_ mode: AudioBackground) {
        log.calls.append("audio(\(["front", "paused", "media"][mode.rawValue]))")
    }
    /// Every word the output was told about the media session's pause, in
    /// order (not in the log, which the flows assert as a whole).
    var mediaPausedWords: [Bool] = []
    func setMediaSessionPaused(_ paused: Bool) { mediaPausedWords.append(paused) }
    func stopPictureInPicture() { log.calls.append("stop-window") }
    /// Every package a command was sent to, in order.
    var dispatchedTo: [String] = []
    /// Every operation a command asked, in order.
    var ops: [AndroidMediaOp] = []
    func dispatchMedia(_ op: AndroidMediaOp, package: String) {
        dispatchedTo.append(package)
        ops.append(op)
        log.calls.append("dispatch(\(op.dispatchKeyword ?? "seek"))")
    }
}

@MainActor
private final class ManualHandle: PauseTimerHandle {
    var cancelled = false
    var fired = false
    var onCancel: (() -> Void)?
    func cancel() {
        guard !cancelled else { return }
        cancelled = true
        if !fired { onCancel?() }
    }
}

/// Timers that run when the test moves time, and a clock that moves with them.
@MainActor
private final class ManualTimers: PauseTimers {
    private struct Entry {
        var due: Double
        var action: @MainActor () -> Void
        var handle: ManualHandle
    }
    let log: Log
    var now = 1_000.0
    private var entries: [Entry] = []

    init(_ log: Log) { self.log = log }

    func schedule(after seconds: TimeInterval, _ action: @escaping @MainActor () -> Void) -> any PauseTimerHandle {
        let handle = ManualHandle()
        entries.append(Entry(due: now + seconds, action: action, handle: handle))
        return handle
    }

    func keepScheduled(named name: String) -> any PauseTimerHandle {
        log.calls.append("task:\(name)")
        let handle = ManualHandle()
        handle.onCancel = { [log] in log.calls.append("task-end:\(name)") }
        return handle
    }

    var pending: Int { entries.filter { !$0.handle.cancelled }.count }

    /// What the media reader does each `readInterval` that passes: it tells the
    /// policy the session once more, as its scheduler does while the guest's
    /// stream runs. A test of a reader that stalls sets it to nil.
    var reader: (@MainActor () -> Void)?
    static let readInterval = 10.0
    private var nextRead = 1_000.0 + ManualTimers.readInterval

    func advance(by seconds: Double) {
        let target = now + seconds
        while true {
            let timer = entries.filter { !$0.handle.cancelled && $0.due <= target }.min(by: { $0.due < $1.due })
            let read = reader != nil && nextRead <= target ? nextRead : nil
            if let read, timer == nil || read < timer!.due {
                now = max(now, read)
                nextRead = read + Self.readInterval
                reader?()
                continue
            }
            guard let next = timer else { break }
            now = max(now, next.due)
            entries.removeAll { $0.handle === next.handle }
            next.handle.fired = true
            next.action()
        }
        if reader == nil { nextRead = max(nextRead, target + Self.readInterval) }
        now = target
    }
}

@MainActor
private final class Settings {
    var mode = BackgroundMode.media
    var run = MediaRunConditions()
}

/// What `onGuestCanBeAskedChanged` was told, in order.
@MainActor
private final class AskabilityLog {
    var told: [Told] = []
    var order: [String] = []
}

private struct Told: Equatable {
    var value: Bool
    /// `guestCanBeAsked` as the controller said it while it told.
    var reading: Bool
}

// MARK: The rig

@MainActor
private struct Rig {
    let controller: PauseController
    let effects: PauseFake
    let media: MediaFake
    let timers: ManualTimers
    let marker: PauseMarker
    let log: Log
    let settings: Settings
    let clock: GuestRunClock
    /// The marker's directory, removed when the rig goes.
    private let scratch: ScratchDirectory

    init(mode: BackgroundMode = .media) throws {
        log = Log()
        effects = PauseFake(log)
        media = MediaFake(log)
        timers = ManualTimers(log)
        settings = Settings()
        settings.mode = mode
        clock = GuestRunClock()
        scratch = try ScratchDirectory("andarium-pause-media-")
        marker = PauseMarker(url: scratch.url.appendingPathComponent("pause.json"))
        let settings = settings
        let timers = timers
        controller = PauseController(
            effects: effects, marker: marker, runClock: clock, spaceWait: { _ in },
            media: MediaBackground(
                effects: media, timers: timers, mode: { settings.mode }, run: { settings.run },
                now: { timers.now }))
        controller.guestDidStart()
        // The start says its level (`MediaModelTests`): a flow is read from here.
        log.calls.removeAll()
        let controller = controller
        timers.reader = {
            guard controller.guestCanBeAsked, controller.mediaState.output.stream == .running,
                  let session = controller.mediaState.session else { return }
            controller.mediaSessionDidChange(session)
        }
    }

    var calls: [String] { log.calls }
    var markerArmed: Bool { FileManager.default.fileExists(atPath: marker.url.path) }

    /// Android plays `session` and its sound reaches the output.
    func play(_ session: MediaSession = musicSession()) {
        controller.mediaSessionDidChange(session)
        controller.audioEvent(.outputStarted)
    }

    var lift: [String] { log.lift }
    func clearCalls() {
        log.calls.removeAll()
        log.lift.removeAll()
    }

    /// Android's output goes to standby: the stream stops and is released, and
    /// the sound window that leaves runs out, so that nothing sounds.
    func standby() {
        controller.audioEvent(.outputStopped)
        controller.audioEvent(.outputReleased)
        timers.advance(by: OutputState.stopWindow + 0.06)
    }

    /// The edge with media playing, as most tests begin.
    func leaveWhilePlaying() {
        play()
        controller.didEnterBackground()
    }
}

// MARK: The edge

@MainActor
struct PauseMediaEdgeTests {
    @Test func mediaThatPlaysKeepsTheGuestRunningInTheEdgesOrder() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        // The sink keeps the session; the hold's bound is armed before
        // anything can wait; the screen goes off, and the hold lands after it;
        // the storage is written back inside the edge's budget; then the
        // guest's cache is trimmed and its microphone closed. Sound reaches the
        // output, so the vCPUs keep full speed.
        #expect(rig.calls == [
            "mic(closed)", "audio(media)", "arm-hold(1.5)", "power-key", "wait-display-off", "hold-when-idle(0.2)", "flush-wait",
            "trim(true)",
        ])
        #expect(rig.controller.phase == .media)
        #expect(rig.markerArmed)
        #expect(!rig.clock.isPaused)
    }

    @Test func theEdgesBudgetAndTheScreenWaitAreBounded() throws {
        let rig = try Rig()
        rig.play()
        let began = DispatchTime.now()
        rig.controller.didEnterBackground()
        let flush = try #require(rig.effects.flushDeadlines.first ?? nil)
        #expect(flush >= began + PauseController.edgeBudget)
        #expect(flush <= began + PauseController.edgeBudget + .milliseconds(150))
        // The screen gets 1.5 s at most, the same bound the hold has.
        let wait = try #require(rig.media.waitDeadlines.first)
        #expect(wait >= began + .milliseconds(1_500))
        #expect(wait <= began + .milliseconds(1_650))
        #expect(rig.media.armed == [1.5])
    }

    @Test func aScreenThatIsOffAlreadyIsLeftAlone() throws {
        let rig = try Rig()
        rig.media.display = false
        rig.leaveWhilePlaying()
        #expect(rig.calls == [
            "mic(closed)", "audio(media)", "arm-hold(1.5)", "hold-when-idle(0.2)", "flush-wait", "trim(true)",
        ])
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(!rig.calls.contains("power-key"))
    }

    @Test func theReturnPressesThePowerKeyOnlyForADisplayThatIsOff() throws {
        let on = try Rig()
        on.leaveWhilePlaying()
        // Something woke the screen meanwhile.
        on.media.display = true
        on.clearCalls()
        on.controller.willEnterForeground()
        #expect(!on.calls.contains("power-key"))
        let off = try Rig()
        off.leaveWhilePlaying()
        off.clearCalls()
        off.controller.willEnterForeground()
        #expect(off.calls.contains("power-key"))
        // A display that cannot be read is not turned off: the wait for it to
        // go off ran out with the screen still on, and nothing says it is off.
        let unknown = try Rig()
        unknown.media.readable = false
        unknown.leaveWhilePlaying()
        #expect(unknown.calls.contains("power-key"))
        unknown.clearCalls()
        unknown.controller.willEnterForeground()
        #expect(!unknown.calls.contains("power-key"))
    }

    @Test func aDisplayThatCannotBeReadIsTurnedOff() throws {
        let rig = try Rig()
        rig.media.display = nil
        rig.leaveWhilePlaying()
        #expect(rig.calls.contains("power-key"))
    }

    @Test func theHoldIsTakenWhetherOrNotTheScreenWentOff() throws {
        let rig = try Rig()
        rig.media.onWait = { rig.media.display = true }
        rig.leaveWhilePlaying()
        let order = rig.calls
        // The hold that waits for quiet comes after the wait for the screen
        // and before the write-back, and it is taken with the screen still on.
        #expect(order.firstIndex(of: "wait-display-off")! < order.firstIndex(of: "hold-when-idle(0.2)")!)
        #expect(order.firstIndex(of: "hold-when-idle(0.2)")! < order.firstIndex(of: "flush-wait")!)
        #expect(!order.contains("hold"))
        #expect(rig.controller.phase == .media)
    }

    @Test func theHoldAfterTheScreenWaitsForTheGuestsRequestsToBeQuiet() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        // The windows the screen's going off tears down finish their GPU
        // requests first: the hold waits for them to be quiet for 0.2 s, and
        // its limit is the bound that was armed before anything could wait.
        #expect(rig.media.idleHolds == [0.2])
        #expect(!rig.calls.contains("hold"))
        #expect(BackgroundMediaMachine.gpuIdleQuiet == 0.2)
        #expect(BackgroundMediaMachine.gpuIdleQuiet < BackgroundMediaMachine.gpuHoldBound)
        let order = rig.calls
        #expect(order.firstIndex(of: "arm-hold(1.5)")! < order.firstIndex(of: "power-key")!)
        #expect(order.firstIndex(of: "wait-display-off")! < order.firstIndex(of: "hold-when-idle(0.2)")!)
        // The write-back and the trim keep their places after it.
        #expect(order.firstIndex(of: "hold-when-idle(0.2)")! < order.firstIndex(of: "flush-wait")!)
        #expect(order.firstIndex(of: "flush-wait")! < order.firstIndex(of: "trim(true)")!)
    }

    @Test func aScreenThatIsOffAlreadyStillWaitsForTheRequestsOfItsWindows() throws {
        let rig = try Rig()
        rig.media.display = false
        rig.leaveWhilePlaying()
        // A screen that went off a moment ago may still be tearing its
        // windows down: the hold waits for the requests whoever pressed the key.
        #expect(rig.media.idleHolds == [0.2])
        #expect(!rig.calls.contains("hold"))
    }

    @Test func theHoldOfAPausedCardWaitsForQuietToo() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputReleased)
        rig.timers.now += 60
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.media.idleHolds == [0.2])
        #expect(!rig.calls.contains("hold"))
    }

    @Test func aHoldThatFollowsNoScreenOffIsTakenAtOnce() throws {
        // The pause modes and a media edge that keeps nothing never turn the
        // screen off: nothing tears its windows down, and the hold is the
        // plain one.
        for mode in [BackgroundMode.pause, .pictureInPicture] {
            let rig = try Rig(mode: mode)
            rig.play()
            rig.controller.didEnterBackground()
            #expect(rig.media.idleHolds.isEmpty, "\(mode)")
            #expect(rig.calls == plainPause, "\(mode)")
        }
        let rig = try Rig()
        rig.controller.audioEvent(.outputStarted)
        rig.controller.didEnterBackground()
        #expect(rig.media.idleHolds.isEmpty)
        #expect(rig.calls.contains("hold"))
    }

    @Test func noGuestNoEdge() throws {
        let rig = try Rig()
        rig.controller.guestDidEnd()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.calls.isEmpty)
    }

    @Test func aSecondEdgeIsIgnored() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.calls.isEmpty)
    }

    // MARK: What does not keep the guest

    private func pauses(_ prepare: (Rig) -> Void) throws -> [String] {
        let rig = try Rig()
        prepare(rig)
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        return rig.calls
    }

    private let plainPause = ["mic(closed)", "hold", "audio(paused)", "quiesce(background,wait)"]

    @Test func thePauseModePausesWhateverPlays() throws {
        let rig = try Rig(mode: .pause)
        rig.play()
        rig.controller.didEnterBackground()
        #expect(rig.calls == plainPause)
    }

    /// A launch can turn the modes off (`BackgroundModeAvailability`): a guest
    /// that stores each of the three choices has Pause in force, pauses at the edge whatever plays, and no
    /// Now Playing card is planned for what Android shows.
    @Test func withTheModesOffAGuestThatStoresAnyChoicePausesAndShowsNoCard() throws {
        let offer = BackgroundModeOffer(mediaPassthrough: true, pictureInPicture: true, availability: .off)
        for stored in BackgroundMode.allCases {
            let inForce = offer.effective(stored)
            let rig = try Rig(mode: inForce)
            rig.play()
            let state = rig.controller.mediaState
            #expect(state.session != nil, "\(stored)")
            #expect(NowPlayingPlan.make(state: state, mode: inForce, now: rig.timers.now) == nil, "\(stored)")
            rig.controller.didEnterBackground()
            #expect(rig.controller.phase == .paused, "\(stored)")
            #expect(rig.calls == plainPause, "\(stored)")
            #expect(rig.clock.isPaused, "\(stored)")
        }
        // The same walk with the modes on keeps Android running for the media
        // it stored, so the rows above prove the switch and not the rig.
        let on = BackgroundModeOffer(mediaPassthrough: true, pictureInPicture: true, availability: .on)
        let rig = try Rig(mode: on.effective(.media))
        rig.play()
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .media)
    }

    @Test func thePictureInPictureModePausesWhereNoWindowCanShow() throws {
        let rig = try Rig(mode: .pictureInPicture)
        rig.play()
        rig.controller.didEnterBackground()
        #expect(rig.calls == plainPause)
    }

    @Test func aGameWithNoSessionPauses() throws {
        #expect(try pauses { $0.controller.audioEvent(.outputStarted) } == plainPause)
    }

    @Test func aCallPauses() throws {
        #expect(try pauses { $0.play(musicSession(usage: 2)) } == plainPause)
    }

    @Test func castingPauses() throws {
        #expect(try pauses { $0.play(musicSession(playbackType: 2)) } == plainPause)
    }

    /// A session that says it plays with no sound, or with sixty seconds of
    /// silence, has been seen playing: it pauses as media does that stopped,
    /// with its card.
    private let cardPause = [
        "mic(closed)", "arm-hold(1.5)", "power-key", "wait-display-off", "hold-when-idle(0.2)", "audio(paused)",
        "quiesce(background,wait)",
    ]

    @Test func aSessionThatSaysPlayingAndWasNeverHeardPausesPlain() throws {
        #expect(try pauses { $0.controller.mediaSessionDidChange(musicSession()) } == plainPause)
    }

    @Test func aSessionStuckPlayingAfterItWasHeardPausesWithItsCard() throws {
        #expect(try pauses {
            $0.play()
            $0.controller.audioEvent(.outputStopped)
            $0.timers.now += 4
        } == cardPause)
    }

    @Test func aLongTrackPausedAfterFifteenMinutesKeepsItsCardAtTheEdge() throws {
        #expect(try pauses {
            $0.play()
            $0.timers.now += 900
            $0.controller.mediaSessionDidChange(musicSession(state: 2))
            $0.controller.audioEvent(.outputStopped)
            $0.timers.now += 30
        } == cardPause)
    }

    @Test func mediaThatStoppedTwentyMinutesAgoHasNoCardAndWakesNothing() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.outputStopped)
        rig.timers.now += 1_200
        // The guest still says PLAYING: stuck, not playing.
        rig.controller.didEnterBackground()
        #expect(rig.calls == plainPause)
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        #expect(rig.calls.isEmpty)
    }

    @Test func aStreamSilentForSixtySecondsPausesWithItsCard() throws {
        #expect(try pauses { $0.play(); $0.controller.audioEvent(.silence) } == cardPause)
    }

    @Test func aRunThatIsNotNormalPauses() throws {
        #expect(try pauses { $0.play(); $0.settings.run = MediaRunConditions(normalRun: false) } == plainPause)
        #expect(try pauses { $0.play(); $0.settings.run = MediaRunConditions(booted: false) } == plainPause)
        #expect(try pauses { $0.play(); $0.settings.run = MediaRunConditions(stopping: true) } == plainPause)
        #expect(try pauses { $0.play(); $0.settings.run = MediaRunConditions(shuttingDown: true) } == plainPause)
    }

    @Test func aStreamThatStoppedLongAgoPausesButOneThatStoppedJustNowDoesNot() throws {
        let stale = try Rig()
        stale.play()
        stale.controller.audioEvent(.outputStopped)
        stale.timers.now += 3.5
        stale.controller.didEnterBackground()
        #expect(stale.controller.phase == .paused)
        let fresh = try Rig()
        fresh.play()
        fresh.controller.audioEvent(.outputStopped)
        fresh.timers.now += 2.5
        fresh.controller.didEnterBackground()
        #expect(fresh.controller.phase == .media)
    }

    @Test func aGuestPausedForSpaceKeepsNoMedia() async throws {
        let rig = try Rig()
        rig.play()
        #expect(rig.controller.beginSpacePause())
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.calls == ["mic(closed)", "hold", "audio(paused)"])
        #expect(rig.controller.phase == .paused)
    }

    // MARK: Media that was paused at the edge

    @Test func pausedMediaWithACardPausesAfterTurningTheScreenOff() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputReleased)
        rig.timers.now += 60
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.calls == [
            "mic(closed)", "arm-hold(1.5)", "power-key", "wait-display-off", "hold-when-idle(0.2)", "audio(paused)",
        "quiesce(background,wait)",
        ])
        #expect(rig.controller.phase == .paused)
        #expect(rig.markerArmed)
        #expect(rig.clock.isPaused)
    }

    @Test func aCardOlderThanTenMinutesIsPlainPause() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputReleased)
        rig.timers.now += 601
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.calls == plainPause)
    }

    @Test func aPausedSessionThatNeverPlayedHasNoCardToKeep() throws {
        let rig = try Rig()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.didEnterBackground()
        #expect(rig.calls == plainPause)
    }

    // MARK: The return

    @Test func theReturnFromKeptMediaRestoresWhatTheEdgeChanged() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.willEnterForeground()
        // Full speed first; the output plays as before; the hold goes; the
        // screen, which needs the GPU and a running guest, comes last, and
        // the microphone with it. No resume: the guest never paused.
        #expect(rig.calls == ["trim(false)", "audio(front)", "release", "power-key", "mic(open)"])
        #expect(rig.controller.phase == .foreground)
        #expect(!rig.markerArmed)
        #expect(rig.controller.guestIsAwake)
    }

    @Test func theReturnAfterTheMediaEndedResumesTheGuestThenRestores() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        #expect(rig.controller.phase == .paused)
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.calls == ["audio(front)", "release", "resume"])
        #expect(rig.markerArmed)
        rig.effects.pendingResume?()
        #expect(rig.calls == ["audio(front)", "release", "resume", "power-key", "mic(open)"])
        #expect(!rig.markerArmed)
        #expect(!rig.clock.isPaused)
    }

    @Test func thePauseModeReturnSetsTheOutputBackToFront() throws {
        let rig = try Rig(mode: .pause)
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.calls == ["audio(front)", "release", "resume"])
    }

    @Test func aControllerWithNoMediaIsAsItWas() throws {
        let log = Log()
        let effects = PauseFake(log)
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-no-media-\(UUID().uuidString)")
        defer { try? FileManager.default.removeItem(at: directory) }
        let marker = PauseMarker(url: directory.appendingPathComponent("pause.json"))
        let controller = PauseController(effects: effects, marker: marker, spaceWait: { _ in })
        controller.guestDidStart()
        controller.mediaSessionDidChange(musicSession())
        controller.audioEvent(.outputStarted)
        controller.audioEvent(.interruptionBegan)
        controller.remoteCommand(.play)
        controller.didEnterBackground()
        #expect(log.calls == ["hold", "quiesce(background,wait)"])
        #expect(controller.mediaState == MediaState())
        #expect(controller.phase == .paused)
        controller.willEnterForeground()
        #expect(log.calls == ["hold", "quiesce(background,wait)", "release", "resume"])
    }
}

// MARK: Behind the edge

@MainActor
struct PauseMediaGraceTests {
    @Test func theGuestPausesTenSecondsAfterTheMediaStops() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        #expect(rig.calls == ["task:media-grace"])
        rig.timers.advance(by: 9.9)
        #expect(rig.controller.phase == .media)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
        rig.timers.advance(by: 0.2)
        // Full speed first, so that the quiesce is not throttled (the guest
        // ran at full speed: its stream still runs); the sink lets go of the
        // session; the storage is written back with the whole budget; the
        // assertion ends after it.
        #expect(rig.calls == [
            "task:media-grace", "trim(false)", "audio(paused)", "quiesce(media ended,wait)",
            "task-end:media-grace",
        ])
        #expect(rig.controller.phase == .paused)
        #expect(rig.clock.isPaused)
        #expect(rig.markerArmed)
        #expect(rig.timers.pending == 0)
    }

    @Test func theQuiesceGetsTheWholeBudgetFromItsOwnStart() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        let began = DispatchTime.now()
        rig.timers.advance(by: 11)
        let deadline = try #require(rig.effects.quiesceDeadlines.last ?? nil)
        #expect(deadline >= began + PauseController.edgeBudget)
        #expect(deadline <= began + PauseController.edgeBudget + .milliseconds(150))
    }

    @Test func bufferingAndConnectingGetTwentyFiveSeconds() throws {
        for waiting in [AndroidPlayback.buffering, AndroidPlayback.connecting] {
            let rig = try Rig()
            rig.leaveWhilePlaying()
            rig.controller.mediaSessionDidChange(musicSession(state: waiting))
            rig.standby()
            rig.timers.advance(by: 24.9)
            #expect(rig.controller.phase == .media, "\(waiting)")
            rig.timers.advance(by: 0.2)
            #expect(rig.controller.phase == .paused, "\(waiting)")
        }
    }

    @Test func mediaThatPlaysAgainEndsTheGrace() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 6)
        rig.clearCalls()
        rig.controller.mediaSessionDidChange(musicSession(state: 3))
        #expect(rig.calls == ["task-end:media-grace"])
        rig.timers.advance(by: 60)
        #expect(rig.controller.phase == .media)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func repeatedLooksDoNotMoveTheEndOfTheGrace() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 5)
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: 4.9)
        #expect(rig.controller.phase == .media)
        rig.timers.advance(by: 0.2)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.filter { $0 == "task:media-grace" }.count == 1)
    }

    @Test func aGraceThatBecomesLongerCountsFromTheLoss() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.standby()
        // Lost at the end of the sound window; ten seconds, since the session
        // plays.
        rig.timers.advance(by: 6)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.buffering))
        rig.timers.advance(by: 18.9)
        #expect(rig.controller.phase == .media)
        rig.timers.advance(by: 0.2)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aGraceThatBecomesShorterCountsFromTheLoss() throws {
        let rig = try Rig()
        rig.play(musicSession(state: AndroidPlayback.buffering))
        rig.controller.didEnterBackground()
        rig.standby()
        rig.timers.advance(by: 12)
        #expect(rig.controller.phase == .media)
        // It has already waited longer than the shorter grace allows.
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 0.1)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aReleasedOutputStartsTheGraceWhenItsSoundWindowEnds() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.outputReleased)
        // A release is a stop at that moment: the window it leaves still
        // sounds, so a start that follows at once flips nothing.
        #expect(rig.calls.isEmpty)
        rig.timers.advance(by: OutputState.stopWindow - 0.1)
        #expect(rig.calls.isEmpty)
        // Nothing plays after it: the grace starts and the vCPUs go to
        // background priority for what is left of the stay.
        rig.timers.advance(by: 0.2)
        #expect(rig.calls == ["task:media-grace", "throttle(true)"])
        rig.timers.advance(by: 10.1)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aStoppedStreamHasThreeSecondsBeforeTheGraceStarts() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 2.9)
        #expect(rig.calls.isEmpty)
        rig.timers.advance(by: 0.3)
        #expect(rig.calls == ["task:media-grace", "throttle(true)"])
        // The guest pauses about thirteen seconds after the sound stopped.
        rig.timers.advance(by: 9.7)
        #expect(rig.controller.phase == .media)
        rig.timers.advance(by: 0.3)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aStreamThatStartsAgainInTheWindowCancelsTheLook() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 1)
        rig.controller.audioEvent(.outputStarted)
        rig.timers.advance(by: 60)
        #expect(rig.controller.phase == .media)
        #expect(!rig.calls.contains("task:media-grace"))
    }

    @Test func sixtySecondsOfSilenceStartTheGraceAndSoundEndsIt() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.silence)
        #expect(rig.calls == ["task:media-grace", "throttle(true)"])
        rig.timers.advance(by: 5)
        rig.controller.audioEvent(.sound)
        #expect(rig.calls == ["task:media-grace", "throttle(true)", "task-end:media-grace", "throttle(false)"])
        rig.timers.advance(by: 60)
        #expect(rig.controller.phase == .media)
    }

    @Test func aStreamThatReopensDuringTheGraceDoesNotEndIt() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.silence)
        rig.clearCalls()
        // A stream opening is not sound: the guest that reopens it inside
        // the grace is quiesced when the grace runs out.
        rig.timers.advance(by: 4)
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputStarted)
        rig.timers.advance(by: 4)
        rig.controller.audioEvent(.outputReleased)
        rig.controller.audioEvent(.outputStarted)
        #expect(rig.controller.phase == .media)
        #expect(!rig.calls.contains("task-end:media-grace"))
        rig.timers.advance(by: 2.1)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(media ended,wait)"))
    }

    @Test func aStreamAudibleFromItsFirstSampleReplacingASilentOneEndsTheGrace() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.silence)
        rig.timers.advance(by: 3)
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputStarted)
        rig.clearCalls()
        // The replacing stream is audible: the runtime says sound at once.
        rig.timers.advance(by: 3)
        rig.controller.audioEvent(.sound)
        #expect(rig.calls == ["task-end:media-grace", "throttle(false)"])
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .media)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func musicAfterAMutedGameIsKeptOnceItsSoundIsReported() throws {
        let rig = try Rig()
        // A muted game's stream was reported silent in front and released.
        rig.play(musicSession(package: "com.example.game", usage: 1))
        rig.controller.audioEvent(.silence)
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: 300)
        // Music plays on a stream that opens later; the runtime says sound at
        // its first audible period, and the person leaves.
        rig.play(musicSession())
        rig.controller.audioEvent(.sound)
        rig.timers.advance(by: 10)
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .media)
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .media)
        // Without the sound event the output is still the muted game's.
        let silent = try Rig()
        silent.play(musicSession(package: "com.example.game"))
        silent.controller.audioEvent(.silence)
        silent.controller.audioEvent(.outputReleased)
        silent.play(musicSession())
        silent.controller.didEnterBackground()
        #expect(silent.controller.phase == .paused)
    }

    @Test func anEdgeAtTheBoundaryOfTheSoundWindowStillEndsWithTheGrace() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.outputStopped)
        rig.timers.now += 3
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .media)
        // The stream qualified at the boundary; nothing else will look again.
        rig.timers.advance(by: 60)
        #expect(rig.controller.phase == .paused)
    }

    @Test func theSoundWindowMayEndWhileTheEdgeWaitsForTheScreen() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.outputStopped)
        rig.timers.now += 2
        // The wait for the screen takes the rest of the window.
        rig.media.onWait = { rig.timers.now += 2 }
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .media)
        #expect(rig.calls.suffix(2) == ["task:media-grace", "throttle(true)"])
    }

    @Test func aRunThatStopsBehindTheEdgeStartsTheGrace() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.settings.run = MediaRunConditions(shuttingDown: true)
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(rig.calls == ["task:media-grace"])
    }

    @Test func theVerdictIsAvailableToTheApplication() throws {
        let rig = try Rig()
        #expect(rig.controller.mediaVerdict == .refuse(.noSession))
        rig.play()
        #expect(rig.controller.mediaVerdict == .keep)
        rig.controller.audioEvent(.silence)
        #expect(rig.controller.mediaVerdict == .refuse(.silent))
    }

    @Test func theGuestCanBeAskedInTheForegroundAndWhileKept() throws {
        let rig = try Rig()
        #expect(rig.controller.guestCanBeAsked && rig.controller.guestIsAwake)
        rig.leaveWhilePlaying()
        #expect(rig.controller.guestCanBeAsked)
        #expect(!rig.controller.guestIsAwake)
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        #expect(!rig.controller.guestCanBeAsked)
    }

    /// The value that `onGuestCanBeAskedChanged` was told, with what the controller said while it was told.
    private func watchingAskability(_ rig: Rig, awake: (@MainActor () -> Void)? = nil) -> AskabilityLog {
        let log = AskabilityLog()
        let controller = rig.controller
        controller.onGuestAwake = {
            log.order.append("awake")
            awake?()
        }
        controller.onGuestCanBeAskedChanged = { value in
            log.told.append(Told(value: value, reading: controller.guestCanBeAsked))
            log.order.append("asked(\(value))")
        }
        return log
    }

    @Test func aGuestPausedBehindTheEdgeIsToldOnceAndWokenByAPlayIsToldOnceMoreWhileTheApplicationIsOut() throws {
        // The background wake of a guest that media paused: no foreground resume, so no awake callback, yet the
        // guest can be asked once its resume finishes.
        let rig = try Rig()
        let log = watchingAskability(rig)
        rig.leaveWhilePlaying()
        #expect(log.told.isEmpty, "kept for the media: it can be asked still")
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        #expect(log.told == [Told(value: false, reading: false)], "the grace ended and the guest paused")
        rig.controller.remoteCommand(.play)
        #expect(log.told.count == 1, "the resume is under way: nothing can be asked yet")
        rig.effects.pendingResume?()
        #expect(log.told == [Told(value: false, reading: false), Told(value: true, reading: true)])
        #expect(rig.controller.phase == .paused && !rig.controller.guestIsAwake, "behind the screen, not in front")
        #expect(!log.order.contains("awake"), "no foreground callback is involved")
        rig.controller.audioEvent(.outputStarted)
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(log.told.count == 2, "a value that did not change is not told")
    }

    @Test func anEdgeThatPausesTheGuestAndTheReturnThatWakesItAreTold() throws {
        let rig = try Rig()
        let log = watchingAskability(rig)
        rig.controller.didEnterBackground()
        #expect(log.told == [Told(value: false, reading: false)])
        rig.controller.willEnterForeground()
        #expect(log.told.count == 1, "the resume is under way")
        rig.effects.pendingResume?()
        #expect(log.told == [Told(value: false, reading: false), Told(value: true, reading: true)])
        #expect(log.order == ["asked(false)", "awake", "asked(true)"], "the application's own work first")
    }

    @Test func aGuestThatEndsAndOneThatStartsAreTold() throws {
        let rig = try Rig()
        let log = watchingAskability(rig)
        rig.controller.guestDidEnd()
        #expect(log.told == [Told(value: false, reading: false)])
        rig.controller.guestDidEnd()
        #expect(log.told.count == 1, "no change, no word")
        rig.controller.guestDidStart()
        #expect(log.told == [Told(value: false, reading: false), Told(value: true, reading: true)])
    }

    // MARK: Interruptions and routes

    @Test func anInterruptionInTheForegroundPausesAndItsEndPlaysAgain() throws {
        let rig = try Rig()
        rig.play()
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionBegan)
        #expect(rig.calls == ["dispatch(pause)"])
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls == ["dispatch(pause)", "dispatch(play)"])
    }

    @Test func anInterruptionThatShouldNotResumeDoesNot() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.interruptionBegan)
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: false))
        #expect(rig.calls.isEmpty)
        // And the end that follows is nobody's to answer.
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls.isEmpty)
    }

    @Test func anInterruptionOfNothingThatPlaysChangesNothing() throws {
        let rig = try Rig()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls.isEmpty)
        let game = try Rig()
        game.play(musicSession(usage: 14))
        game.controller.audioEvent(.interruptionBegan)
        #expect(game.calls.isEmpty)
    }

    @Test func anInterruptionBehindTheEdgePausesTheGuestAtOnceUnderAnAssertion() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionBegan)
        #expect(rig.calls == [
            "dispatch(pause)", "task:media-quiesce", "trim(false)", "audio(paused)",
            "quiesce(interruption,wait)", "task-end:media-quiesce",
        ])
        #expect(rig.controller.phase == .paused)
        #expect(rig.timers.pending == 0)
    }

    @Test func itsEndWakesTheGuestFirstThenPlays() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        // It waits a moment for another interruption that may follow at once.
        #expect(rig.calls.isEmpty)
        rig.timers.advance(by: 0.6)
        #expect(rig.calls == ["task:media-remote", "audio(media)", "resume"])
        rig.effects.pendingResume?()
        #expect(rig.calls.last == "dispatch(play)")
        rig.controller.audioEvent(.outputStarted)
        #expect(rig.controller.phase == .media)
    }

    @Test func anEndThatANewerInterruptionOvertookDoesNotWakeAndQuiesceTheGuest() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.controller.audioEvent(.interruptionBegan)
        rig.timers.advance(by: 5)
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.phase == .paused)
        // The newer interruption's end is the one that plays.
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.timers.advance(by: 0.6)
        #expect(rig.calls == ["task:media-remote", "audio(media)", "resume"])
    }

    @Test func anEndThatArrivesBeforeTheForegroundResumeFinishesStillPlays() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.willEnterForeground()
        #expect(!rig.controller.guestCanBeAsked)
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        // The guest is still coming back: nothing can be asked of it yet.
        #expect(rig.calls.isEmpty)
        rig.effects.pendingResume?()
        #expect(rig.calls.filter { $0 == "dispatch(play)" }.count == 1)
        #expect(rig.media.dispatchedTo.last == "com.example.music")
        // And only once.
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls.filter { $0 == "dispatch(play)" }.count == 1)
    }

    @Test func anEndThatWaitedBehindTheEdgeAndFiresAfterTheReturnStillPlays() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.controller.willEnterForeground()
        rig.clearCalls()
        rig.timers.advance(by: 0.6)
        #expect(rig.calls.isEmpty)
        rig.effects.pendingResume?()
        #expect(rig.calls.filter { $0 == "dispatch(play)" }.count == 1)
    }

    @Test func aNewInterruptionWhileTheEndWaitsForTheResumeInheritsIt() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.willEnterForeground()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.controller.audioEvent(.interruptionBegan)
        rig.clearCalls()
        rig.effects.pendingResume?()
        // The newer interruption has not ended: nothing plays yet.
        #expect(!rig.calls.contains("dispatch(play)"))
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls.filter { $0 == "dispatch(play)" }.count == 1)
    }

    @Test func aPauseOrStopAfterTheEndCancelsThePlayWaitingForTheResume() throws {
        for command in [RemoteCommand.pause, .stop] {
            let rig = try Rig()
            rig.play(musicSession(actions: [.play, .pause, .stop]))
            rig.controller.didEnterBackground()
            rig.controller.audioEvent(.interruptionBegan)
            rig.controller.willEnterForeground()
            rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
            // The person asks for it to stay paused before the guest is back.
            rig.controller.remoteCommand(command)
            rig.clearCalls()
            rig.effects.pendingResume?()
            #expect(!rig.calls.contains("dispatch(play)"), "\(command)")
        }
    }

    @Test func aPauseAfterTheEndCancelsTheWaitBehindTheEdgeToo() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.controller.remoteCommand(.pause)
        rig.clearCalls()
        rig.timers.advance(by: 5)
        #expect(rig.calls.isEmpty)
        #expect(rig.timers.pending == 0)
    }

    @Test func aRouteLostAfterTheEndCancelsThePlayToo() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.willEnterForeground()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        // Headphones unplugged before the guest is back: nothing plays by
        // itself afterwards.
        rig.controller.audioEvent(.routeLost)
        rig.clearCalls()
        rig.effects.pendingResume?()
        #expect(!rig.calls.contains("dispatch(play)"))
    }

    @Test func aPlayLeftWaitingForTheResumeIsDroppedAtTheNextBackgroundEdge() throws {
        // The person returns and leaves again before the resume finishes, with
        // the session paused: the resume that finishes in the paused phase must
        // not leave the Play for an unrelated return an hour later.
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.willEnterForeground()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.didEnterBackground()
        rig.effects.pendingResume?()
        rig.timers.advance(by: 3_600)
        rig.clearCalls()
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        #expect(!rig.calls.contains("dispatch(play)"))
        #expect(rig.media.ops.filter { $0 == .play }.isEmpty)
    }

    @Test func aPlayWaitingForTheResumeIsDroppedAtAnEdgeEvenIfTheGuestIsBackSoon() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.willEnterForeground()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        // Out and back again inside the resume window.
        rig.controller.didEnterBackground()
        rig.controller.willEnterForeground()
        rig.clearCalls()
        rig.effects.pendingResume?()
        #expect(!rig.calls.contains("dispatch(play)"))
    }

    @Test func aWaitingPlayIsSpentByTheResumeItWaitedFor() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.willEnterForeground()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.effects.pendingResume?()
        #expect(rig.media.ops.filter { $0 == .play }.count == 1)
        // A later interruption that is pausing nothing, and a later resume,
        // play nothing by that end.
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputStopped)
        rig.timers.now += 60
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.media.ops.filter { $0 == .play }.count == 1)
    }

    @Test func anInterruptionDoesNotReplayMusicThePersonAlreadyPaused() throws {
        // The person paused in the Android app: the stream stopped and was
        // released, and the session was not read again, so it still says
        // PLAYING. Ten minutes later a call comes and goes.
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.now += 600
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.timers.advance(by: 5)
        #expect(rig.calls.isEmpty)
        // Nor does a lost route send a pause to what does not play.
        rig.controller.audioEvent(.routeLost)
        #expect(rig.calls.isEmpty)
        // And behind the edge the guest stays as the edge left it.
        let behind = try Rig()
        behind.play()
        behind.controller.audioEvent(.outputStopped)
        behind.controller.audioEvent(.outputReleased)
        behind.controller.didEnterBackground()
        behind.timers.advance(by: 600)
        behind.clearCalls()
        behind.controller.audioEvent(.interruptionBegan)
        behind.controller.audioEvent(.interruptionEnded(shouldResume: true))
        behind.timers.advance(by: 5)
        #expect(behind.calls.isEmpty)
    }

    @Test func aFreshReadOfAPlayingSessionIsEvidenceItPlays() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.now += 600
        // The session is read again after the stream ended and still plays
        // (buffering, say): it is playing, and the interruption pauses it.
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.buffering))
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionBegan)
        #expect(rig.calls == ["dispatch(pause)"])
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls == ["dispatch(pause)", "dispatch(play)"])
    }

    @Test func anInterruptionRightAfterTheStreamReleasedStillQuiescesTheGuest() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.outputReleased)
        rig.clearCalls()
        // The session still says PLAYING: the interruption stops it at once.
        rig.controller.audioEvent(.interruptionBegan)
        #expect(rig.calls.contains("dispatch(pause)"))
        #expect(rig.calls.contains("quiesce(interruption,wait)"))
        #expect(rig.controller.phase == .paused)
        let front = try Rig()
        front.play()
        front.controller.audioEvent(.outputReleased)
        front.clearCalls()
        front.controller.audioEvent(.interruptionBegan)
        #expect(front.calls == ["dispatch(pause)"])
        let route = try Rig()
        route.play()
        route.controller.audioEvent(.outputReleased)
        route.clearCalls()
        route.controller.audioEvent(.routeLost)
        #expect(route.calls == ["dispatch(pause)"])
    }

    @Test func anInterruptionThatNeverEndedDoesNotPlayLaterMediaByItself() throws {
        // In front: the first interruption paused the media and its end never
        // came; the person paused again; a later interruption found nothing
        // playing, so its end plays nothing.
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputStopped)
        rig.timers.now += 10
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.timers.advance(by: 5)
        #expect(rig.calls.isEmpty)
        // And behind the edge, where the guest is paused already.
        let behind = try Rig()
        behind.leaveWhilePlaying()
        behind.controller.audioEvent(.interruptionBegan)
        behind.timers.now += 10
        behind.clearCalls()
        behind.controller.audioEvent(.interruptionBegan)
        behind.controller.audioEvent(.interruptionEnded(shouldResume: true))
        behind.timers.advance(by: 5)
        #expect(behind.calls.isEmpty)
    }

    @Test func anInterruptionPlaysOnlyTheSessionItPaused() throws {
        let front = try Rig()
        front.play()
        front.controller.audioEvent(.interruptionBegan)
        front.controller.mediaSessionDidChange(musicSession(package: "com.example.other", state: 2))
        front.clearCalls()
        front.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(front.calls.isEmpty)
        let behind = try Rig()
        behind.leaveWhilePlaying()
        behind.controller.audioEvent(.interruptionBegan)
        // Another app's media is the session when the interruption ends.
        behind.play(musicSession(package: "com.example.other"))
        behind.clearCalls()
        behind.controller.audioEvent(.interruptionEnded(shouldResume: true))
        behind.timers.advance(by: 1)
        #expect(behind.calls.isEmpty)
        #expect(behind.media.dispatchedTo == ["com.example.music"])
    }

    @Test func anInterruptionThatEndsInThePauseModeWakesNothing() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.interruptionBegan)
        rig.settings.mode = .pause
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls.isEmpty)
    }

    @Test func aRouteLostPausesWhileAnythingPlays() throws {
        let rig = try Rig()
        rig.play()
        rig.clearCalls()
        rig.controller.audioEvent(.routeLost)
        #expect(rig.calls == ["dispatch(pause)"])
        // Not an interruption: nothing plays again by itself.
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls == ["dispatch(pause)"])
    }

    @Test func aRouteLostBehindTheEdgePausesAndTheGraceFollows() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.routeLost)
        #expect(rig.calls == ["dispatch(pause)"])
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 10.1)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aRouteLostWhileNothingPlaysSaysNothing() throws {
        let rig = try Rig()
        rig.controller.audioEvent(.routeLost)
        #expect(rig.calls.isEmpty)
    }
}

// MARK: The vCPUs' background priority follows the sound

/// A guest that runs behind the screen is throttled only while no sound
/// reaches the output: the sound path has about 20 ms of slack, which vCPUs at
/// background priority do not keep.
// MARK: The word that the media session is paused

/// The output is told that the kept card says paused (it rests its engine for
/// the guest's silence), after the guest's own answer and in the media mode
/// only.
@MainActor
struct PauseMediaRestWordTests {
    @Test func aSessionThatPlaysIsToldNothing() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.timers.advance(by: 30)
        #expect(rig.media.mediaPausedWords.isEmpty)
    }

    @Test func theGuestsAnswerThatItPausedTellsTheOutputOnce() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        #expect(rig.media.mediaPausedWords == [true])
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused, positionMs: 2_000))
        rig.timers.advance(by: 5)
        #expect(rig.media.mediaPausedWords == [true])
    }

    @Test func aTapAloneTellsTheOutputNothing() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.remoteCommand(.pause)
        #expect(rig.calls.contains("dispatch(pause)"))
        #expect(rig.media.mediaPausedWords.isEmpty)
        // The guest's word follows, and the output hears it then.
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        #expect(rig.media.mediaPausedWords == [true])
    }

    @Test func theGuestPlayingAgainWithdrawsIt() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.playing))
        rig.controller.audioEvent(.outputStarted)
        #expect(rig.media.mediaPausedWords == [true, false])
    }

    @Test func aSessionThatEndsWithdrawsIt() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.mediaSessionDidChange(nil)
        #expect(rig.media.mediaPausedWords == [true, false])
    }

    @Test func theQuiesceWithdrawsIt() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.timers.advance(by: 11)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("audio(paused)"))
        #expect(rig.media.mediaPausedWords == [true, false])
    }

    @Test func theReturnToTheFrontWithdrawsIt() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.willEnterForeground()
        #expect(rig.calls.contains("audio(front)"))
        #expect(rig.media.mediaPausedWords == [true, false])
    }

    @Test func aGuestThatRestartsWithdrawsIt() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.guestDidRestart()
        #expect(rig.media.mediaPausedWords == [true, false])
    }

    @Test func aGuestThatEndsWithdrawsIt() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.guestDidEnd()
        #expect(rig.media.mediaPausedWords == [true, false])
    }

    @Test func aPausedSessionInTheFrontIsToldNothing() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        #expect(rig.media.mediaPausedWords.isEmpty)
    }

    /// With the background modes off (`BackgroundModeAvailability.off`) the
    /// mode in force is Pause for every stored choice: no card is planned (and
    /// the plan carries the remote commands, so none is enabled), no remote
    /// command reaches Android, and the output is never told the session is
    /// paused, exactly as for a guest that stores Pause.
    @Test func withTheModesOffThereIsNoCardNoRemoteCommandAndNoLevel() throws {
        let offer = BackgroundModeOffer(mediaPassthrough: true, pictureInPicture: true, availability: .off)
        for stored in BackgroundMode.allCases {
            let inForce = offer.effective(stored)
            let rig = try Rig(mode: inForce)
            rig.play()
            rig.controller.didEnterBackground()
            rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
            rig.timers.advance(by: 30)
            let state = rig.controller.mediaState
            #expect(NowPlayingPlan.make(state: state, mode: inForce, now: rig.timers.now) == nil, "\(stored)")
            #expect(!NowPlayingPlan.showsPaused(state: state, mode: inForce, now: rig.timers.now), "\(stored)")
            rig.clearCalls()
            for command in [RemoteCommand.play, .pause, .togglePlayPause, .nextTrack] {
                rig.controller.remoteCommand(command)
            }
            #expect(!rig.calls.contains { $0.hasPrefix("dispatch") }, "\(stored)")
            #expect(rig.media.mediaPausedWords.isEmpty, "\(stored)")
        }
        // The same walk with the modes on tells the output, so that the rows
        // above prove the switch and not the rig.
        let on = BackgroundModeOffer(mediaPassthrough: true, pictureInPicture: true, availability: .on)
        let rig = try Rig(mode: on.effective(.media))
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        #expect(rig.media.mediaPausedWords == [true])
    }

    /// A session that says it plays while its sound is silent (a long quiet
    /// passage, a track gap) is not one that paused: the card may say paused
    /// for it, the output is told nothing and keeps playing its silence.
    @Test func aPlayingSessionsLongSilentPassageIsToldNothing() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession())
        rig.controller.audioEvent(.silence)
        rig.timers.advance(by: 120)
        #expect(rig.media.mediaPausedWords.isEmpty)
        rig.controller.mediaSessionDidChange(musicSession(positionMs: 90_000))
        rig.timers.advance(by: 120)
        #expect(rig.media.mediaPausedWords.isEmpty)
    }

    /// The application ends: the output is told the rest is over, and what the
    /// guest says after the quiesce does not begin one again.
    @Test func theQuiesceAtTerminationWithdrawsItAndItStaysWithdrawn() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        #expect(rig.media.mediaPausedWords == [true])
        rig.controller.willTerminate()
        #expect(rig.media.mediaPausedWords == [true, false])
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused, positionMs: 5_000))
        rig.timers.advance(by: 30)
        #expect(rig.media.mediaPausedWords == [true, false])
    }

    @Test func thePauseModeTellsNothing() throws {
        let rig = try Rig(mode: .pause)
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        #expect(rig.media.mediaPausedWords.isEmpty)
    }
}

/// What the person asked of the session stands for the next Toggle until the
/// guest answers or the bound passes: a frame that only carries news of the
/// state the host saw does not drop it, and a Play that waits in a wake counts.
@MainActor
struct PauseMediaToggleIntentTests {
    @Test func aNewFrameOfThePlayingSessionBetweenTwoTogglesDoesNotAskForThePauseTwice() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
        // Android has not obeyed yet: a title and a position of the session
        // that still says playing.
        rig.controller.mediaSessionDidChange(musicSession(title: "Next", positionMs: 2_500))
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.calls == ["dispatch(pause)", "dispatch(play)"])
    }

    @Test func aReReadOfTheHeldFrameBetweenTwoTogglesDoesNotAskForThePauseTwice() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(source: .bridge, frame: 1))
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
        rig.controller.mediaSessionDidChange(musicSession(source: .bridge, frame: 1))
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.calls == ["dispatch(pause)", "dispatch(play)"])
    }

    @Test func aFrameThatAnswersThePauseAndThenContradictsItFollowsTheSession() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        // The person plays in Android's own app right after: the next Toggle
        // pauses.
        rig.controller.mediaSessionDidChange(musicSession(positionMs: 3_000))
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.calls.filter { $0.hasPrefix("dispatch") } == ["dispatch(pause)", "dispatch(pause)"])
    }

    @Test func aFrameOfAnotherSessionEndsTheIntent() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
        rig.controller.mediaSessionDidChange(musicSession(package: "com.example.other"))
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.media.dispatchedTo.suffix(2) == ["com.example.music", "com.example.other"])
        #expect(rig.calls == ["dispatch(pause)", "dispatch(pause)"])
    }

    @Test func theBoundStillEndsAnIntentThatNothingAnswered() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
        rig.controller.mediaSessionDidChange(musicSession(title: "Next"))
        rig.timers.advance(by: MediaState.commandBound + 0.1)
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.calls == ["dispatch(pause)", "dispatch(pause)"])
    }

    /// The guest is paused behind the edge: the first Toggle wakes it with a
    /// Play that waits for the resume.
    private func wakeByAToggle(_ rig: Rig, actions: MediaActions = [.play, .pause, .skipToNext]) {
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused, actions: actions))
        rig.timers.advance(by: 11)
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
    }

    @Test func twoTogglesDuringAWakeAreAPlayAndAPauseThatCancelsIt() throws {
        let rig = try Rig()
        wakeByAToggle(rig)
        rig.controller.remoteCommand(.togglePlayPause)
        rig.effects.pendingResume?()
        #expect(!rig.calls.contains("dispatch(play)"))
        #expect(rig.controller.phase == .paused)
    }

    @Test func threeTogglesDuringAWakeSendOnePlay() throws {
        let rig = try Rig()
        wakeByAToggle(rig)
        rig.controller.remoteCommand(.togglePlayPause)
        rig.controller.remoteCommand(.togglePlayPause)
        rig.effects.pendingResume?()
        #expect(rig.calls.filter { $0 == "dispatch(play)" }.count == 1)
    }

    @Test func aStopThatCancelsTheWakesPlayCountsAsAskedForTheNextToggle() throws {
        let rig = try Rig()
        wakeByAToggle(rig, actions: [.play, .pause, .stop, .skipToNext])
        rig.controller.remoteCommand(.stop)
        rig.controller.remoteCommand(.togglePlayPause)
        rig.effects.pendingResume?()
        #expect(rig.calls.filter { $0 == "dispatch(play)" }.count == 1)
    }

    @Test func aSecondToggleOfASessionThatOffersNoPauseLeavesTheWakesPlayAlone() throws {
        let rig = try Rig()
        wakeByAToggle(rig, actions: [.play, .skipToNext])
        rig.controller.remoteCommand(.togglePlayPause)
        rig.effects.pendingResume?()
        #expect(rig.calls.filter { $0 == "dispatch(play)" }.count == 1)
    }
}

@MainActor
struct PauseMediaThrottleTests {
    @Test func aGuestThatPlaysKeepsFullSpeedBehindTheEdgeAndAfterEverySessionFrame() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        #expect(!rig.calls.contains("throttle(true)"))
        rig.clearCalls()
        rig.controller.mediaSessionDidChange(musicSession())
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputStarted)
        rig.timers.advance(by: 60)
        #expect(rig.controller.phase == .media)
        #expect(!rig.calls.contains { $0.hasPrefix("throttle") })
    }

    @Test func theThrottleCameBackWhenTheSoundWindowEndsAndNotBefore() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.outputStopped)
        // The hold is the output's own sound window, Android's output standby:
        // a gap between two tracks that the stream does not outlast changes
        // nothing.
        rig.timers.advance(by: OutputState.stopWindow - 0.1)
        #expect(!rig.calls.contains { $0.hasPrefix("throttle") })
        rig.timers.advance(by: 0.2)
        #expect(rig.calls == ["task:media-grace", "throttle(true)"])
    }

    @Test func aGapThatTheWindowCoversFlapsNothing() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        for _ in 0..<5 {
            rig.controller.audioEvent(.outputStopped)
            rig.timers.advance(by: OutputState.stopWindow - 0.5)
            rig.controller.audioEvent(.outputStarted)
            rig.timers.advance(by: 10)
        }
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.phase == .media)
    }

    @Test func theGuestsRecoveryFromAnUnderrunFlapsNothingBehindTheEdge() throws {
        // Stop, release, prepare and start within about ten milliseconds, as
        // often as the host's output runs dry: no throttle for the gap.
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        for _ in 0..<4 {
            rig.controller.audioEvent(.outputStopped)
            rig.controller.audioEvent(.outputReleased)
            rig.timers.advance(by: 0.01)
            #expect(!rig.controller.isThrottled)
            rig.controller.audioEvent(.outputStarted)
            rig.timers.advance(by: 5)
        }
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.phase == .media)
    }

    @Test func aStandbyThrottlesOneSoundWindowAfterTheStreamStopped() throws {
        // The release comes half a second after the stop, and the window the
        // stop left does not start again from it.
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 0.5)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: OutputState.stopWindow - 0.5 - 0.1)
        #expect(!rig.controller.isThrottled)
        rig.timers.advance(by: 0.2)
        #expect(rig.controller.isThrottled)
        #expect(rig.calls == ["task:media-grace", "throttle(true)"])
    }

    @Test func soundThatStartsAgainLiftsTheThrottleAtOnce() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.standby()
        #expect(rig.controller.isThrottled)
        rig.clearCalls()
        rig.controller.audioEvent(.outputStarted)
        // The grace goes with it: the rule holds again.
        #expect(rig.calls == ["task-end:media-grace", "throttle(false)"])
        #expect(!rig.controller.isThrottled)
    }

    @Test func silenceThrottlesAndSoundLifts() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.silence)
        #expect(rig.calls == ["task:media-grace", "throttle(true)"])
        rig.controller.audioEvent(.sound)
        #expect(rig.calls.suffix(2) == ["task-end:media-grace", "throttle(false)"])
    }

    @Test func aThrottledGuestIsRestoredBeforeItIsQuiescedOrReturned() throws {
        let quiesced = try Rig()
        quiesced.leaveWhilePlaying()
        quiesced.standby()
        quiesced.clearCalls()
        quiesced.timers.advance(by: 10.1)
        #expect(quiesced.calls.prefix(2) == ["throttle(false)", "trim(false)"])
        let returned = try Rig()
        returned.leaveWhilePlaying()
        returned.standby()
        returned.clearCalls()
        returned.controller.willEnterForeground()
        #expect(returned.calls == [
            "task-end:media-grace", "throttle(false)", "trim(false)", "audio(front)", "release", "power-key", "mic(open)",
        ])
    }

    @Test func aGuestThatRestartsIsThrottledAgainWhateverTheOldKernelWas() throws {
        // The new kernel's vCPUs have no policy: it is asked again, also of a
        // guest that was throttled already.
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.outputReleased)
        rig.clearCalls()
        rig.controller.guestDidRestart()
        #expect(rig.calls.contains("throttle(true)"))
        #expect(rig.controller.isThrottled)
    }

    @Test func theThrottleIsOnlyOfAGuestThatRunsUnseen() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.outputReleased)
        #expect(!rig.calls.contains { $0.hasPrefix("throttle") })
        #expect(!rig.controller.isThrottled)
    }
}

// MARK: Remote commands

@MainActor
struct PauseMediaRemoteTests {
    /// The guest paused at the edge with a card kept: the sound stopped, the
    /// session says paused, and the app is out of the foreground.
    private func pausedBehindTheEdge(_ rig: Rig) {
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        rig.clearCalls()
    }

    @Test func aCommandInTheForegroundGoesStraightToTheSession() throws {
        let rig = try Rig()
        rig.play()
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
        rig.controller.remoteCommand(.nextTrack)
        #expect(rig.calls == ["dispatch(pause)", "dispatch(next)"])
    }

    @Test func aCommandWhileKeptGoesStraightToTheSession() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.remoteCommand(.previousTrack)
        #expect(rig.calls == ["dispatch(previous)"])
    }

    @Test func aCommandTheSessionDoesNotOfferGoesNowhere() throws {
        let rig = try Rig()
        rig.play(musicSession(actions: [.play, .pause]))
        rig.clearCalls()
        rig.controller.remoteCommand(.nextTrack)
        rig.controller.remoteCommand(.stop)
        rig.controller.remoteCommand(.changePlaybackPosition(seconds: 4))
        #expect(rig.calls.isEmpty)
    }

    @Test func thePauseModeAnswersNoCommand() throws {
        let rig = try Rig(mode: .pause)
        rig.play()
        rig.clearCalls()
        rig.controller.remoteCommand(.pause)
        #expect(rig.calls.isEmpty)
    }

    @Test func aPlayWakesThePausedGuestAndWaitsForTheOutput() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.play)
        // The assertion first; the sink claims the session before the guest
        // wakes; the microphone is closed, as behind any edge.
        #expect(rig.calls == ["task:media-remote", "audio(media)", "resume"])
        #expect(rig.controller.phase == .paused)
        #expect(!rig.controller.guestCanBeAsked)
        rig.effects.pendingResume?()
        #expect(rig.calls.last == "dispatch(play)")
        #expect(!rig.clock.isPaused)
        rig.clearCalls()
        rig.controller.audioEvent(.outputStarted)
        // The audio mode keeps the application running: the guest is kept as
        // at the edge, and its grace waits on the session read.
        #expect(rig.calls == ["task-end:media-remote", "trim(true)", "task:media-grace"])
        #expect(rig.controller.phase == .media)
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(rig.calls.last == "task-end:media-grace")
        rig.timers.advance(by: 60)
        #expect(rig.controller.phase == .media)
    }

    @Test func aPlayThatNeverStartsPausesTheGuestAgainAfterEightSeconds() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.play)
        rig.effects.pendingResume?()
        rig.clearCalls()
        rig.timers.advance(by: 7.9)
        #expect(rig.calls.isEmpty)
        rig.timers.advance(by: 0.2)
        // The assertion stays until the quiesce has been asked.
        #expect(rig.calls == ["audio(paused)", "quiesce(media did not start,wait)", "task-end:media-remote"])
        #expect(rig.controller.phase == .paused)
        #expect(rig.clock.isPaused)
        #expect(rig.timers.pending == 0)
    }

    @Test func aPauseOrStopToAPausedGuestIsAlreadyDone() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.pause)
        rig.controller.remoteCommand(.stop)
        #expect(rig.calls.isEmpty)
    }

    @Test func otherCommandsWakeThePausedGuestToo() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.nextTrack)
        #expect(rig.calls == ["task:media-remote", "audio(media)", "resume"])
        rig.effects.pendingResume?()
        #expect(rig.calls.last == "dispatch(next)")
    }

    @Test func commandsThatArriveWhileTheGuestWakesWaitInOrderAndAreBounded() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.play)
        rig.controller.remoteCommand(.nextTrack)
        rig.controller.remoteCommand(.previousTrack)
        for _ in 0..<20 { rig.controller.remoteCommand(.nextTrack) }
        rig.effects.pendingResume?()
        let dispatched = rig.calls.filter { $0.hasPrefix("dispatch") }
        #expect(Array(dispatched.prefix(3)) == ["dispatch(play)", "dispatch(next)", "dispatch(previous)"])
        #expect(dispatched.count == 4)
        // Once the guest is back a command goes straight on. The Play that
        // went out stands for its bound as what the session will do, so the
        // Toggle comes after it.
        rig.timers.advance(by: MediaState.commandBound + 0.5)
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.calls == ["dispatch(play)"])
    }

    @Test func aGuestWokenTwiceAtOnceResumesOnce() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.play)
        rig.controller.remoteCommand(.play)
        #expect(rig.calls.filter { $0 == "resume" }.count == 1)
    }

    @Test func aSkipAfterALongQuiescedStayCountsOnlyWhatPlayed() throws {
        let rig = try Rig()
        // The bridge says 1:00 while the output is released; the person leaves
        // and the guest pauses for four minutes.
        rig.play(musicSession(
            actions: [.seekTo], positionMs: 60_000, updatedMs: 0, durationMs: 3_600_000, source: .bridge))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: OutputState.stopWindow + 0.1)
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        rig.timers.advance(by: 240)
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.controller.audioEvent(.outputStarted)
        rig.clearCalls()
        rig.controller.remoteCommand(.skipForward(seconds: 15))
        #expect(rig.media.ops == [.seek(positionMs: 75_000)])
    }

    @Test func everyCommandNamesTheSessionItGoesTo() throws {
        let rig = try Rig()
        rig.play(musicSession(package: "com.example.player"))
        rig.controller.remoteCommand(.nextTrack)
        #expect(rig.media.dispatchedTo == ["com.example.player"])
        let kept = try Rig()
        kept.play(musicSession(package: "com.example.player"))
        kept.controller.didEnterBackground()
        kept.controller.remoteCommand(.pause)
        kept.controller.audioEvent(.routeLost)
        #expect(kept.media.dispatchedTo == ["com.example.player", "com.example.player"])
    }

    @Test func aCommandQueuedForOneSessionIsNotSentToAnother() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.play)
        // Another app's session takes over while the guest wakes.
        rig.controller.mediaSessionDidChange(musicSession(package: "com.example.other", state: 2))
        rig.clearCalls()
        rig.effects.pendingResume?()
        #expect(!rig.calls.contains { $0.hasPrefix("dispatch") })
        #expect(rig.media.dispatchedTo.isEmpty)
    }

    @Test func aCommandIsResolvedAgainWhereItGoesOut() throws {
        let rig = try Rig()
        // The session offered Play when the command came and offers only Pause
        // when it goes out.
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.play)
        rig.controller.mediaSessionDidChange(musicSession(state: 2, actions: [.pause]))
        rig.clearCalls()
        rig.effects.pendingResume?()
        #expect(!rig.calls.contains { $0.hasPrefix("dispatch") })
    }

    @Test func theOutputStartingBeforeTheResumeFinishesKeepsTheQueuedPlay() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.play)
        rig.controller.audioEvent(.outputStarted)
        #expect(rig.controller.phase == .paused)
        rig.clearCalls()
        rig.effects.pendingResume?()
        #expect(rig.calls.filter { $0 == "dispatch(play)" }.count == 1)
        // The guest plays, so it is kept as at the edge, and no timeout runs.
        #expect(rig.controller.phase == .media)
        rig.controller.mediaSessionDidChange(musicSession())
        rig.timers.advance(by: 30)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func aCommandToAGuestThatIsBeingResumedIsNotSent() throws {
        let rig = try Rig()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.didEnterBackground()
        rig.controller.willEnterForeground()
        #expect(!rig.controller.guestCanBeAsked)
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        #expect(rig.calls.isEmpty)
        rig.effects.pendingResume?()
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        #expect(rig.calls == ["dispatch(play)"])
    }

    @Test func aPlayWhileShuttingDownWakesNothing() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.settings.run = MediaRunConditions(shuttingDown: true)
        rig.controller.remoteCommand(.play)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls.isEmpty)
        let stopping = try Rig()
        pausedBehindTheEdge(stopping)
        stopping.settings.run = MediaRunConditions(stopping: true)
        stopping.controller.remoteCommand(.play)
        #expect(stopping.calls.isEmpty)
    }

    @Test func aRunThatStartsStoppingWhileTheGuestWakesGetsNoCommand() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.play)
        rig.settings.run = MediaRunConditions(shuttingDown: true)
        rig.clearCalls()
        rig.effects.pendingResume?()
        #expect(!rig.calls.contains { $0.hasPrefix("dispatch") })
    }

    @Test func theToggleOfAPausedSessionThatOffersOnlyPauseWakesNothing() throws {
        let rig = try Rig()
        rig.play(musicSession(actions: [.pause]))
        rig.controller.didEnterBackground()
        rig.controller.mediaSessionDidChange(musicSession(state: 2, actions: [.pause]))
        rig.timers.advance(by: 11)
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.calls.isEmpty)
    }

    @Test func theToggleOfAPausedCardThatTheGuestStillCallsPlayingPlays() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        // The sound stopped and the grace ran out, but the cached session
        // still says PLAYING.
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 20)
        #expect(rig.controller.phase == .paused)
        #expect(rig.controller.mediaState.session?.state == AndroidPlayback.playing)
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.calls == ["task:media-remote", "audio(media)", "resume"])
        rig.effects.pendingResume?()
        #expect(rig.calls.last == "dispatch(play)")
        #expect(rig.media.dispatchedTo == ["com.example.music"])
    }

    @Test func noCardNoWake() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.timers.now += 601
        rig.controller.remoteCommand(.play)
        #expect(rig.calls.isEmpty)
    }

    @Test func aGuestPausedForPlainPauseWithNoMediaIsNotWoken() throws {
        let rig = try Rig(mode: .pause)
        rig.play()
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        #expect(rig.calls.isEmpty)
    }

    @Test func aGuestPausedForSpaceIsNeverWokenByACommand() async throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        #expect(rig.controller.beginSpacePause())
        _ = await rig.controller.settleSpacePause()
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls.isEmpty)
    }

    @Test func theReturnWhileTheGuestWakesDropsTheCommandsAndRestoresAfterIt() throws {
        let rig = try Rig()
        pausedBehindTheEdge(rig)
        rig.controller.remoteCommand(.play)
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.calls == ["task-end:media-remote", "audio(front)", "release"])
        rig.effects.pendingResume?()
        #expect(!rig.calls.contains("dispatch(play)"))
        #expect(rig.calls.suffix(2) == ["power-key", "mic(open)"])
        #expect(rig.controller.phase == .foreground)
        rig.timers.advance(by: 30)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }
}

// MARK: The other lifecycle paths

@MainActor
struct PauseMediaLifecycleTests {
    @Test func aSpacePauseBehindTheEdgeEndsTheMediaPhaseAndKeepsTheHold() async throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.clearCalls()
        #expect(rig.controller.beginSpacePause())
        #expect(rig.calls == ["task-end:media-grace", "trim(false)", "audio(paused)"])
        #expect(rig.controller.phase == .paused)
        #expect(rig.clock.isPaused)
        let outcome = await rig.controller.settleSpacePause()
        #expect(outcome == .held)
        #expect(rig.calls.contains("suspend(low space,resident)"))
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
        rig.timers.advance(by: 60)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })

        // The return leaves it paused, and the person's resume brings the
        // screen and the microphone back.
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.calls == ["audio(front)", "release"])
        rig.effects.resumesAtOnce = true
        let began = rig.controller.resumeFromSpacePause(finished: {})
        #expect(began)
        #expect(rig.calls == ["audio(front)", "release", "resume", "power-key", "mic(open)"])
    }

    @Test func aSpacePauseBeginsOnlyWhereTheGuestRuns() async throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        #expect(rig.controller.phase == .paused)
        #expect(!rig.controller.beginSpacePause())
    }

    @Test func terminationBehindTheEdgeWritesBackUnthrottled() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.willTerminate()
        #expect(rig.calls == ["trim(false)", "quiesce(terminating,wait)"])
        #expect(!rig.markerArmed)
    }

    @Test func terminationWhilePausedForSpaceBehindTheEdgeSettlesTheHostAndWritesNothing() async throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        #expect(rig.controller.beginSpacePause())
        _ = await rig.controller.settleSpacePause()
        rig.clearCalls()
        rig.controller.willTerminate()
        // The RAM is not written to a device short of space; the host's GPU
        // and video work is settled within the edge's wait.
        #expect(rig.calls.contains("settle-host(wait)"))
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func terminationWhileTheGuestWasQuiescedBehindTheEdgeSettlesTheHost() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        #expect(rig.controller.phase == .paused)
        rig.clearCalls()
        rig.controller.willTerminate()
        #expect(rig.calls.contains("settle-host(wait)"))
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func theRunEndingBehindTheEdgeCancelsEverythingAndForgetsTheMedia() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.clearCalls()
        rig.controller.guestDidEnd()
        // What the phase did to the host is given back before it is
        // forgotten: the microphone opens and the audio mode goes to front.
        #expect(rig.calls == ["task-end:media-grace", "trim(false)", "mic(open)", "audio(front)"])
        #expect(rig.controller.mediaState == MediaState())
        #expect(rig.controller.phase == .paused)
        rig.timers.advance(by: 60)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
        #expect(rig.timers.pending == 0)
    }

    @Test func aGuestThatRestartsBehindTheEdgeIsThrottledAndTrimmedAgain() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.guestDidRestart()
        // And nothing of the old kernel's media counts: the grace waits for
        // fresh evidence.
        #expect(rig.calls == ["trim(true)", "throttle(true)", "mic(closed)", "task:media-grace"])
        let front = try Rig()
        front.controller.guestDidRestart()
        #expect(front.calls.isEmpty)
    }

    @Test func aGuestThatRestartedIsNotKeptOnTheOldKernelsPlayback() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.guestDidRestart()
        #expect(rig.controller.mediaState == MediaState())
        rig.timers.advance(by: 1_200)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(media ended,wait)"))
    }

    @Test func aGuestThatRestartedAndPlaysAgainWithinTheGraceIsKept() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.guestDidRestart()
        rig.timers.advance(by: 6)
        rig.play()
        rig.timers.advance(by: 600)
        #expect(rig.controller.phase == .media)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func aWokenGuestThatRestartsBeforeItsOutputStartsStillEndsInAQuiesce() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        rig.controller.remoteCommand(.play)
        rig.effects.pendingResume?()
        rig.clearCalls()
        // The woken guest restarts itself before any sound.
        rig.controller.guestDidRestart()
        #expect(rig.controller.phase == .media)
        #expect(rig.timers.pending > 0)
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(media ended,wait)"))
        #expect(rig.clock.isPaused)
        #expect(rig.timers.pending == 0)
        // The same, with the restart while the guest is still resuming.
        let early = try Rig()
        early.leaveWhilePlaying()
        early.controller.mediaSessionDidChange(musicSession(state: 2))
        early.timers.advance(by: 11)
        early.controller.remoteCommand(.play)
        early.controller.guestDidRestart()
        early.timers.advance(by: 120)
        early.effects.pendingResume?()
        #expect(early.controller.phase == .paused)
        #expect(early.calls.contains("quiesce(media ended,wait)"))
        #expect(!early.calls.contains("dispatch(play)"))
    }

    @Test func aWokenGuestThatRestartsAndPlaysAgainIsKept() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        rig.controller.remoteCommand(.play)
        rig.effects.pendingResume?()
        rig.controller.guestDidRestart()
        rig.timers.advance(by: 5)
        rig.play()
        rig.timers.advance(by: 600)
        #expect(rig.controller.phase == .media)
    }

    @Test func aRestartDropsWhatWaitedForTheOldGuest() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.controller.guestDidRestart()
        rig.clearCalls()
        rig.timers.advance(by: 5)
        #expect(rig.calls.isEmpty)
        let woken = try Rig()
        woken.leaveWhilePlaying()
        woken.controller.mediaSessionDidChange(musicSession(state: 2))
        woken.timers.advance(by: 11)
        woken.controller.remoteCommand(.play)
        woken.controller.guestDidRestart()
        woken.clearCalls()
        woken.effects.pendingResume?()
        #expect(!woken.calls.contains("dispatch(play)"))
    }

    @Test func terminatingEndsAllTrafficToTheGuest() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.willTerminate()
        rig.clearCalls()
        #expect(!rig.controller.guestCanBeAsked)
        rig.controller.remoteCommand(.pause)
        rig.controller.audioEvent(.routeLost)
        rig.controller.audioEvent(.interruptionBegan)
        rig.timers.advance(by: 30)
        #expect(rig.calls.isEmpty)
        #expect(rig.media.dispatchedTo.isEmpty)
        // A guest paused behind the edge is not woken by a Play either.
        let paused = try Rig()
        paused.leaveWhilePlaying()
        paused.controller.mediaSessionDidChange(musicSession(state: 2))
        paused.timers.advance(by: 11)
        paused.controller.willTerminate()
        paused.clearCalls()
        paused.controller.remoteCommand(.play)
        paused.controller.audioEvent(.interruptionEnded(shouldResume: true))
        paused.timers.advance(by: 5)
        #expect(paused.calls.isEmpty)
        // In front too.
        let front = try Rig()
        front.play()
        front.controller.willTerminate()
        front.clearCalls()
        front.controller.remoteCommand(.pause)
        front.controller.audioEvent(.routeLost)
        #expect(front.calls.isEmpty)
    }

    @Test func aGuestThatEndedCannotBeAsked() throws {
        let rig = try Rig()
        rig.play()
        #expect(rig.controller.guestCanBeAsked)
        rig.controller.guestDidEnd()
        #expect(!rig.controller.guestCanBeAsked)
        rig.clearCalls()
        rig.controller.remoteCommand(.pause)
        #expect(rig.calls.isEmpty)
    }

    @Test func aRunEndedBehindTheGraceStillTellsTheOutputItIsInFront() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        #expect(rig.controller.phase == .paused)
        rig.clearCalls()
        rig.controller.guestDidEnd()
        #expect(rig.calls == ["mic(open)", "audio(front)"])
    }

    @Test func theMediaPhaseSurvivesNothingWhenAGuestRunsAfterTheEnd() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.guestDidEnd()
        rig.clearCalls()
        rig.controller.guestDidStart()
        rig.controller.willEnterForeground()
        #expect(!rig.calls.contains("power-key"))
    }

    @Test func aSpacePauseThatLeavesTheGuestRunningInFrontRestoresTheScreenAndMicrophone() async throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        #expect(rig.controller.beginSpacePause())
        rig.controller.willEnterForeground()
        rig.effects.readings = (0..<64).map { UInt64($0) * 100_000_000 }
        rig.effects.resumesAtOnce = true
        rig.clearCalls()
        let outcome = await rig.controller.settleSpacePause()
        #expect(outcome == .running)
        #expect(rig.calls.suffix(2) == ["power-key", "mic(open)"])
    }

    @Test func aQuickReturnAndLeaveAgainStartsTheMediaPhaseAgain() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.willEnterForeground()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        // The screen was turned on again at the return, so it goes off again.
        #expect(rig.calls == [
            "mic(closed)", "audio(media)", "arm-hold(1.5)", "power-key", "wait-display-off", "hold-when-idle(0.2)", "flush-wait",
            "trim(true)",
        ])
    }

    @Test func losingFocusStillOnlyFlushes() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.willResignActive()
        #expect(rig.calls == ["flush"])
    }
}

// MARK: The sequences of the reviews

/// Each of the reviews' sequences, on the controller, so that the whole path
/// is exercised: the machine's decision, the effects and their order.
@MainActor
struct PauseMediaSequenceTests {
    private func full(
        package: String = "com.example.music", state: Int = AndroidPlayback.playing
    ) -> MediaSession {
        musicSession(
            package: package, state: state, actions: [.play, .pause, .stop, .skipToNext, .skipToPrevious])
    }

    private func dispatches(_ rig: Rig) -> [String] { rig.calls.filter { $0.hasPrefix("dispatch") } }

    /// Interrupted behind the edge with the stream gone, the end came and the
    /// guest woke for it (the settle passed, the resume is outstanding).
    private func wakingForTheEnd(_ rig: Rig) {
        rig.play(full())
        rig.controller.didEnterBackground()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.audioEvent(.outputReleased)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.timers.advance(by: 0.7)
    }

    // MARK: N7, N8, N9

    @Test func aPauseOrStopWhileTheEndsPlayWakesTheGuestCancelsThePlay() throws {
        for command in [RemoteCommand.pause, .stop] {
            let rig = try Rig()
            wakingForTheEnd(rig)
            #expect(rig.calls.contains("resume"))
            rig.controller.remoteCommand(command)
            rig.clearCalls()
            rig.effects.pendingResume?()
            // Nothing is asked of Android, and the guest pauses again.
            #expect(dispatches(rig).isEmpty, "\(command)")
            #expect(rig.calls.contains("quiesce(media did not start,wait)"), "\(command)")
            #expect(rig.controller.phase == .paused)
            #expect(rig.timers.pending == 0)
        }
    }

    @Test func aPlayThenAPauseDuringTheWakeSendsNeitherInTheWrongOrder() throws {
        let rig = try Rig()
        rig.play(full())
        rig.controller.didEnterBackground()
        rig.controller.mediaSessionDidChange(full(state: 2))
        rig.timers.advance(by: 11)
        rig.controller.remoteCommand(.play)
        rig.controller.remoteCommand(.pause)
        rig.clearCalls()
        rig.effects.pendingResume?()
        #expect(dispatches(rig).isEmpty)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aPauseAfterAnEarlyStartStillEndsTheWake() throws {
        // The output started before the resume returned (a Play of the
        // person's own); a Stop behind it goes out after what was asked.
        let rig = try Rig()
        rig.play(full())
        rig.controller.didEnterBackground()
        rig.controller.mediaSessionDidChange(full(state: 2))
        rig.timers.advance(by: 11)
        rig.controller.remoteCommand(.nextTrack)
        rig.controller.mediaSessionDidChange(full())
        rig.controller.audioEvent(.outputStarted)
        rig.controller.remoteCommand(.stop)
        rig.clearCalls()
        rig.effects.pendingResume?()
        // D4: Next was asked first and goes out, then the Stop.
        #expect(dispatches(rig) == ["dispatch(next)", "dispatch(stop)"])
    }

    @Test func aStaleSettleTimerCannotWakeTheGuestAfterAForegroundVisit() throws {
        // N9: the end behind the edge, a visit of 0.1 s, out again 0.2 s later.
        let rig = try Rig()
        rig.play(full())
        rig.controller.didEnterBackground()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.mediaSessionDidChange(full(state: 2))
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.timers.advance(by: 0.1)
        rig.controller.willEnterForeground()
        rig.timers.advance(by: 0.2)
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.timers.advance(by: 0.6)
        rig.effects.pendingResume?()
        rig.timers.advance(by: 30)
        #expect(!rig.calls.contains("resume"))
        #expect(dispatches(rig).isEmpty)
        #expect(rig.timers.pending == 0)
    }

    // MARK: The stale session

    @Test func aFrameThatRepeatsTheSessionAfterTheReleaseAuthorisesNothingTenMinutesLater() throws {
        for foreground in [true, false] {
            let rig = try Rig()
            rig.play(full())
            if !foreground { rig.controller.didEnterBackground() }
            rig.controller.audioEvent(.outputStopped)
            rig.controller.audioEvent(.outputReleased)
            rig.timers.advance(by: 0.2)
            rig.controller.mediaSessionDidChange(full())
            rig.timers.advance(by: 600)
            if !foreground { rig.controller.willEnterForeground(); rig.effects.pendingResume?() }
            rig.clearCalls()
            rig.controller.audioEvent(.interruptionBegan)
            rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
            rig.controller.audioEvent(.routeLost)
            rig.timers.advance(by: 5)
            #expect(dispatches(rig).isEmpty, "foreground \(foreground)")
        }
    }

    @Test func aFirstBufferingFrameIsEnoughForARouteLostBeforeAnyStream() throws {
        // N11.
        let rig = try Rig()
        rig.controller.mediaSessionDidChange(full(state: AndroidPlayback.buffering))
        rig.timers.advance(by: 0.4)
        rig.controller.audioEvent(.routeLost)
        #expect(dispatches(rig) == ["dispatch(pause)"])
    }

    @Test func anInterruptionFifteenSecondsIntoABufferingGraceQuiescesAndPlaysAgain() throws {
        // N12.
        let rig = try Rig()
        rig.play(full())
        rig.controller.didEnterBackground()
        rig.controller.mediaSessionDidChange(full(state: AndroidPlayback.buffering))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: 15)
        #expect(rig.controller.phase == .media)
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionBegan)
        #expect(rig.calls.contains("dispatch(pause)"))
        #expect(rig.calls.contains("quiesce(interruption,wait)"))
        #expect(rig.controller.phase == .paused)
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.timers.advance(by: 0.7)
        #expect(rig.calls.contains("resume"))
    }

    @Test func anInterruptionDuringAGraceOfAPausedSessionQuiescesAndPlaysNothingAfter() throws {
        let rig = try Rig()
        rig.play(full())
        rig.controller.didEnterBackground()
        rig.controller.mediaSessionDidChange(full(state: 2))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionBegan)
        #expect(rig.calls.contains("quiesce(interruption,wait)"))
        #expect(!rig.calls.contains("dispatch(pause)"))
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.timers.advance(by: 5)
        #expect(!rig.calls.contains("resume"))
    }

    // MARK: A background interruption of a waking guest, a space pause of one

    @Test func anInterruptionWhileTheGuestWakesQuiescesItAndSendsNoPlayIntoTheCall() throws {
        // LB1.
        let rig = try Rig()
        rig.play(full())
        rig.controller.didEnterBackground()
        rig.controller.mediaSessionDidChange(full(state: 2))
        rig.timers.advance(by: 11)
        rig.controller.remoteCommand(.play)
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionBegan)
        #expect(rig.controller.phase == .paused)
        rig.effects.pendingResume?()
        #expect(dispatches(rig).isEmpty)
        // The guest is paused again once the resume has returned.
        #expect(rig.calls.contains("quiesce(interruption,wait)"))
        #expect(rig.timers.pending == 0)
    }

    @Test func aSpacePauseWhileTheGuestWakesEndsTheWake() async throws {
        // LB2.
        let rig = try Rig()
        rig.play(full())
        rig.controller.didEnterBackground()
        rig.controller.mediaSessionDidChange(full(state: 2))
        rig.timers.advance(by: 11)
        rig.controller.remoteCommand(.play)
        rig.clearCalls()
        #expect(rig.controller.beginSpacePause())
        #expect(rig.controller.isPausedForSpace)
        #expect(rig.calls == ["task-end:media-remote", "audio(paused)"])
        rig.effects.pendingResume?()
        #expect(dispatches(rig).isEmpty)
        rig.timers.advance(by: 30)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    // MARK: R1, R3, R5, R11

    @Test func aFrameOfAnEarlierGuestRunIsNotCurrent() throws {
        // R1.
        let rig = try Rig()
        rig.play(full())
        rig.controller.didEnterBackground()
        let before = rig.controller.guestRun
        rig.controller.guestDidRestart()
        #expect(rig.controller.guestRun != before)
        // The new guest plays something that is not media; the old bridge's
        // frame arrives late.
        rig.controller.audioEvent(.outputStarted)
        rig.controller.mediaSessionDidChange(full(), uptimeMs: nil, guestRun: before)
        #expect(rig.controller.mediaState.session == nil)
        rig.timers.advance(by: 11)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(media ended,wait)"))
    }

    @Test func aFrameOfTheCurrentRunIsTaken() throws {
        let rig = try Rig()
        rig.play(full())
        rig.controller.didEnterBackground()
        rig.controller.guestDidRestart()
        rig.controller.audioEvent(.outputStarted)
        rig.controller.mediaSessionDidChange(full())
        rig.timers.advance(by: 60)
        #expect(rig.controller.phase == .media)
    }

    @Test func aResumeThatReturnsAfterItsRunEndedOnlyArrives() throws {
        // R3: a resume asked of the old run returns while the new guest's own
        // resume is outstanding. It must not make the new guest awake.
        let rig = try Rig()
        rig.controller.didEnterBackground()
        rig.controller.willEnterForeground()
        let old = rig.effects.pendingResume
        rig.controller.guestDidEnd()
        rig.controller.guestDidStart()
        rig.controller.didEnterBackground()
        rig.controller.willEnterForeground()
        #expect(!rig.controller.guestIsAwake)
        rig.controller.mediaSessionDidChange(full(state: AndroidPlayback.buffering))
        rig.controller.audioEvent(.routeLost)
        rig.clearCalls()
        old?()
        #expect(!rig.controller.guestIsAwake)
        #expect(dispatches(rig).isEmpty)
        rig.effects.pendingResume?()
        #expect(rig.controller.guestIsAwake)
        #expect(dispatches(rig) == ["dispatch(pause)"])
    }

    @Test func aRecoveryIsDroppedWhenAnotherSessionIsSelected() throws {
        // R5.
        let rig = try Rig()
        wakingForTheEnd(rig)
        rig.effects.pendingResume?()
        #expect(dispatches(rig).contains("dispatch(play)"))
        // The person selects another session, paused, and another interruption
        // begins, and ends with the permission to resume.
        let other = full(package: "com.example.b", state: 2)
        rig.controller.mediaSessionDidChange(other)
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.timers.advance(by: 5)
        #expect(rig.media.dispatchedTo.filter { $0 == "com.example.b" }.isEmpty)
    }

    @Test func aBufferingGraceThatARestartShortensKeepsItsOriginalDeadline() throws {
        // R11: the grace of a buffering session is 25 s from the loss; the
        // restart makes it 10 s from the same loss, not from the restart.
        let rig = try Rig()
        rig.play(full())
        rig.controller.didEnterBackground()
        rig.controller.mediaSessionDidChange(full(state: AndroidPlayback.buffering))
        rig.standby()
        rig.timers.advance(by: 9)
        rig.controller.guestDidRestart()
        rig.timers.advance(by: 0.9)
        #expect(rig.controller.phase == .media)
        rig.timers.advance(by: 0.2)
        #expect(rig.controller.phase == .paused)
    }

    // MARK: D1 to D7

    @Test func anInterruptionDoesNotReplayWhatThePersonPausedBeforeAndroidSaidSo() throws {
        // D1.
        let rig = try Rig()
        rig.play(full())
        rig.controller.remoteCommand(.pause)
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.mediaSessionDidChange(full(state: 2))
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.timers.advance(by: 5)
        #expect(dispatches(rig).isEmpty)
        // The same behind the edge.
        let behind = try Rig()
        behind.play(full())
        behind.controller.didEnterBackground()
        behind.controller.remoteCommand(.pause)
        behind.controller.audioEvent(.interruptionBegan)
        behind.controller.audioEvent(.interruptionEnded(shouldResume: true))
        behind.clearCalls()
        behind.timers.advance(by: 5)
        #expect(!behind.calls.contains("resume"))
    }

    @Test func anInterruptionThatNeverPausedThePlayerAuthorisesNoPlay() throws {
        // D2: it began while the guest resumed, a PAUSED frame came, then the
        // end, then the resume returned.
        let rig = try Rig()
        rig.controller.didEnterBackground()
        rig.controller.willEnterForeground()
        rig.controller.mediaSessionDidChange(full(state: AndroidPlayback.buffering))
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.mediaSessionDidChange(full(state: 2))
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        rig.clearCalls()
        rig.effects.pendingResume?()
        #expect(dispatches(rig).isEmpty)
        // Not even when the Pause was owed and the session still plays.
        let again = try Rig()
        again.controller.didEnterBackground()
        again.controller.willEnterForeground()
        again.controller.mediaSessionDidChange(full())
        again.controller.audioEvent(.outputStarted)
        again.controller.audioEvent(.interruptionBegan)
        again.controller.audioEvent(.interruptionEnded(shouldResume: true))
        again.clearCalls()
        again.effects.pendingResume?()
        #expect(dispatches(again).isEmpty)
    }

    @Test func aPauseOwedAfterARouteLostDuringAResumeSurvivesTheBackgroundEdge() throws {
        // D3.
        let rig = try Rig()
        rig.controller.didEnterBackground()
        rig.controller.willEnterForeground()
        rig.controller.mediaSessionDidChange(full())
        rig.controller.audioEvent(.outputStarted)
        rig.controller.audioEvent(.routeLost)
        rig.clearCalls()
        rig.controller.didEnterBackground()
        // Playback is not kept on the speaker: no keep, no measures.
        #expect(!rig.calls.contains("trim(true)"))
        #expect(rig.controller.phase == .paused)
        rig.effects.pendingResume?()
        #expect(rig.calls.contains("quiesce(background,wait)"))
        #expect(rig.controller.phase == .paused)
    }

    @Test func aPauseOwedAfterARouteLostIsSentWhenTheResumeReturnsInFront() throws {
        let rig = try Rig()
        rig.controller.didEnterBackground()
        rig.controller.willEnterForeground()
        rig.controller.mediaSessionDidChange(full())
        rig.controller.audioEvent(.outputStarted)
        rig.controller.audioEvent(.routeLost)
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        // The resume takes a minute: the evidence is long past, the session
        // still says it plays, and the Pause is owed all the same.
        rig.timers.advance(by: 60)
        rig.clearCalls()
        rig.effects.pendingResume?()
        #expect(dispatches(rig) == ["dispatch(pause)"])
    }

    @Test func aPauseWithNoPauseOfferedIsAStopAndWithNeitherTheGuestIsQuiesced() throws {
        // D7, in front and behind the edge.
        let stopOnly = try Rig()
        stopOnly.play(musicSession(actions: [.stop]))
        stopOnly.controller.audioEvent(.routeLost)
        #expect(dispatches(stopOnly) == ["dispatch(stop)"])

        let behind = try Rig()
        behind.play(musicSession(actions: [.stop]))
        behind.controller.didEnterBackground()
        behind.clearCalls()
        behind.controller.audioEvent(.routeLost)
        #expect(dispatches(behind) == ["dispatch(stop)"])

        let neither = try Rig()
        neither.play(musicSession(actions: []))
        neither.controller.didEnterBackground()
        neither.clearCalls()
        neither.controller.audioEvent(.routeLost)
        #expect(dispatches(neither).isEmpty)
        #expect(neither.calls.contains("quiesce(route lost,wait)"))
        #expect(neither.controller.phase == .paused)

        // In front nothing more is done: the person sees the screen.
        let front = try Rig()
        front.play(musicSession(actions: []))
        front.clearCalls()
        front.controller.audioEvent(.routeLost)
        #expect(front.calls.isEmpty)
    }

    // MARK: D5, D6

    @Test func aSoundDeviceResetEndsASilenceThroughTheSoundTheRuntimeReports() throws {
        let rig = try Rig()
        rig.play(full())
        rig.controller.audioEvent(.silence)
        // The device is reset: the runtime reports SOUND while a silence is in
        // force, and the stream that starts next is sounding.
        rig.controller.audioEvent(.outputReleased)
        rig.controller.audioEvent(.sound)
        rig.controller.audioEvent(.outputStarted)
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .media)
    }

    @Test func aGuestThatStartsAfterTheApplicationLeftIsPausedAtOnce() throws {
        // D6.
        let rig = try Rig()
        rig.controller.guestDidEnd()
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.guestDidStart()
        #expect(rig.calls == ["mic(closed)", "hold", "audio(paused)", "quiesce(background,wait)"])
        #expect(rig.controller.phase == .paused)
        #expect(rig.markerArmed)
        #expect(rig.clock.isPaused)
        // The return resumes it as any paused guest.
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.calls == ["audio(front)", "release", "resume"])
    }
}

// MARK: Showing what the host knows

@MainActor
struct PauseMediaShownTests {
    @Test func theMediaChangeHookRunsAfterAnInputThatChangedTheMediaOrThePhase() throws {
        let rig = try Rig()
        var changes = 0
        rig.controller.onMediaChanged = { changes += 1 }
        rig.play()
        // One for the session and one for the stream.
        #expect(changes == 2)
        rig.controller.didEnterBackground()
        #expect(changes == 3)
        // Nothing changed: the same frame again.
        let before = changes
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(changes == before)
        rig.controller.willEnterForeground()
        #expect(changes == before + 1)
    }

    @Test func theHookSeesTheStateAfterTheEffectsAndMayFeedTheControllerAgain() throws {
        let rig = try Rig()
        var seen: [PauseController.Phase] = []
        var fed = false
        rig.controller.onMediaChanged = {
            seen.append(rig.controller.phase)
            // An input made from the hook is carried out, not lost behind the
            // loop it came from.
            if seen.count == 2, !fed {
                fed = true
                rig.controller.audioEvent(.outputStopped)
            }
        }
        rig.play()
        #expect(seen.count >= 2)
        if case .stopped = rig.controller.mediaState.output.stream {} else {
            Issue.record("the input made from the hook was not carried out")
        }
    }
}

// MARK: The first review's findings

/// R1: a guest that records when the person leaves must not keep the
/// microphone open behind the screen on any path of the edge.
@MainActor
struct PauseMediaMicrophoneTests {
    private func leave(mode: BackgroundMode = .media, _ prepare: (Rig) -> Void = { $0.play() }) throws -> Rig {
        let rig = try Rig(mode: mode)
        prepare(rig)
        rig.clearCalls()
        rig.controller.didEnterBackground()
        return rig
    }

    @Test func thePauseModeClosesTheMicrophoneBeforeAnythingElse() throws {
        let rig = try leave(mode: .pause)
        #expect(rig.calls.first == "mic(closed)")
        #expect(rig.calls == ["mic(closed)", "hold", "audio(paused)", "quiesce(background,wait)"])
    }

    @Test func aGameWithNoSessionClosesItFirst() throws {
        let rig = try leave { $0.controller.audioEvent(.outputStarted) }
        #expect(rig.calls.first == "mic(closed)")
    }

    @Test func theRetainedCardPauseClosesItBeforeTheScreenWait() throws {
        let rig = try leave {
            $0.play()
            $0.controller.audioEvent(.outputStopped)
            $0.timers.now += 4
        }
        #expect(rig.calls == [
            "mic(closed)", "arm-hold(1.5)", "power-key", "wait-display-off", "hold-when-idle(0.2)", "audio(paused)",
            "quiesce(background,wait)",
        ])
    }

    @Test func theKeepPathClosesItBeforeTheScreenAndTheHold() throws {
        let rig = try leave()
        #expect(rig.calls == [
            "mic(closed)", "audio(media)", "arm-hold(1.5)", "power-key", "wait-display-off", "hold-when-idle(0.2)", "flush-wait",
            "trim(true)",
        ])
    }

    @Test func aGuestThatStartsBehindTheScreenHasItClosed() throws {
        let rig = try Rig(mode: .pause)
        rig.controller.guestDidEnd()
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.guestDidStart()
        #expect(rig.calls.contains("mic(closed)"))
        #expect(rig.calls.firstIndex(of: "mic(closed)")! < rig.calls.firstIndex(of: "quiesce(background,wait)")!)
    }

    @Test func everyReturnOpensItAgain() throws {
        let rig = try leave(mode: .pause)
        rig.clearCalls()
        rig.controller.willEnterForeground()
        // The guest is resumed first, and the microphone is the person's again
        // once it is back.
        #expect(!rig.calls.contains("mic(open)"))
        rig.effects.pendingResume?()
        #expect(rig.calls.contains("mic(open)"))
    }

    @Test func aMicrophoneClosedForAPausedGuestStaysClosedOnlyWhileItIsAway() throws {
        let rig = try leave(mode: .pause)
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.calls.first == "mic(closed)")
    }
}

// MARK: A reading expires

/// A reading of the session stands for a bounded time on the host's clock: a
/// refresh that stalls, fails or cannot be read leaves no "playing" that keeps
/// the guest running.
@MainActor
struct PauseMediaStaleReadingTests {
    @Test func aGuestWhoseReadingsStopIsPausedAfterTheirLifetimeAndTheGrace() throws {
        let rig = try Rig()
        rig.timers.reader = nil
        rig.leaveWhilePlaying()
        rig.clearCalls()
        // No read comes back (one stalls, or each fails): the last "playing"
        // stands for its lifetime and no longer.
        rig.timers.advance(by: 30)
        #expect(rig.controller.phase == .media)
        #expect(rig.calls.isEmpty)
        rig.timers.advance(by: 11)
        #expect(rig.calls == ["task:media-grace"])
        rig.timers.advance(by: 10.2)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(media ended,wait)"))
    }

    @Test func aReadingThatKeepsComingKeepsTheGuestForAsLongAsItPlays() throws {
        let rig = try Rig()
        rig.timers.reader = nil
        rig.leaveWhilePlaying()
        rig.clearCalls()
        for _ in 0..<60 {
            rig.timers.advance(by: 10)
            rig.controller.mediaSessionDidChange(musicSession())
        }
        #expect(rig.controller.phase == .media)
        #expect(rig.calls.isEmpty)
    }

    @Test func aReadingThatComesInsideTheGraceEndsIt() throws {
        let rig = try Rig()
        rig.timers.reader = nil
        rig.leaveWhilePlaying()
        rig.timers.advance(by: 45)
        rig.clearCalls()
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(rig.calls == ["task-end:media-grace"])
        rig.timers.advance(by: 30)
        #expect(rig.controller.phase == .media)
    }

    @Test func anEdgeWithAnOldReadingPausesTheGuest() throws {
        let rig = try Rig()
        rig.timers.reader = nil
        rig.play()
        // The reader is silent while the person stays in Andarium.
        rig.timers.advance(by: 90)
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(background,wait)"))
    }

    @Test func aPausedCardIsNotAffectedByTheAgeOfTheReading() throws {
        let rig = try Rig()
        rig.timers.reader = nil
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        #expect(rig.controller.phase == .paused)
        rig.timers.advance(by: 300)
        let state = rig.controller.mediaState
        #expect(state.cardIsKept(at: rig.timers.now))
    }
}

// MARK: A Pause the host asked stands on the host's own deadline

/// A route loss or a call ends the playback whatever Android does with the
/// command: a Pause that went out is not a Pause that was obeyed, and the guest
/// is paused when the session still plays after the host's own deadline.
@MainActor
struct PauseMediaAskedPauseTests {
    @Test func aRouteLossPauseThatAndroidIgnoresPausesTheGuestAtTheDeadline() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.routeLost)
        #expect(rig.calls == ["dispatch(pause)"])
        // Android says "playing" at every read and its sound goes on.
        rig.timers.advance(by: 7.5)
        #expect(rig.controller.phase == .media)
        rig.timers.advance(by: 1)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(pause not obeyed,wait)"))
    }

    @Test func aRouteLossPauseThatAndroidObeysLeavesTheGraceToEndTheGuest() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.routeLost)
        rig.clearCalls()
        rig.timers.advance(by: 1)
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 30)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(media ended,wait)"))
        #expect(!rig.calls.contains("quiesce(pause not obeyed,wait)"))
    }

    @Test func aRouteLossInFrontThatAndroidIgnoredIsNotKeptAtTheEdge() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.routeLost)
        rig.timers.advance(by: 2)
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(background,wait)"))
    }

    @Test func aCallThatBeginsJustBeforeTheEdgeIsNotKept() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.interruptionBegan)
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(background,wait)"))
    }

    @Test func mediaThatPlaysAgainAfterAPausedRouteLossIsKeptAtTheEdge() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.routeLost)
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 5)
        // The person plays it again.
        rig.controller.mediaSessionDidChange(musicSession())
        rig.controller.audioEvent(.outputStarted)
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .media)
    }

    @Test func aPlayFromTheLockScreenEndsTheAskedPause() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.routeLost)
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 4)
        rig.controller.remoteCommand(.play)
        rig.controller.mediaSessionDidChange(musicSession())
        rig.controller.audioEvent(.outputStarted)
        rig.timers.advance(by: 30)
        #expect(rig.controller.phase == .media)
    }
}

// MARK: A command is for the card it was given for

/// iOS hands a command over on a queue of its own; by the time the application
/// takes it, another session may have become the selected one.
@MainActor
struct PauseMediaRemoteCardTests {
    private let a = "com.example.a"
    private let b = "com.example.b"

    private func rigPlaying(_ package: String) throws -> Rig {
        let rig = try Rig()
        rig.controller.mediaSessionDidChange(musicSession(package: package))
        rig.controller.audioEvent(.outputStarted)
        rig.clearCalls()
        return rig
    }

    @Test func aCommandForCardAThatArrivesAfterBBecameCurrentReachesNobody() throws {
        let rig = try rigPlaying(a)
        let card = RemoteCardBinding(package: a, run: rig.controller.guestRun)
        rig.controller.mediaSessionDidChange(musicSession(package: b))
        rig.clearCalls()
        rig.controller.remoteCommand(.pause, for: card)
        #expect(rig.media.dispatchedTo.isEmpty)
        #expect(rig.calls.isEmpty)
    }

    @Test func aCommandForTheCardThatIsCurrentReachesItsSession() throws {
        let rig = try rigPlaying(a)
        let card = RemoteCardBinding(package: a, run: rig.controller.guestRun)
        rig.controller.remoteCommand(.pause, for: card)
        #expect(rig.media.dispatchedTo == [a])
    }

    @Test func aCommandForAnEarlierRunReachesNobody() throws {
        let rig = try rigPlaying(a)
        let card = RemoteCardBinding(package: a, run: rig.controller.guestRun)
        rig.controller.guestDidRestart()
        // The restarted guest's session is the same app, read again.
        rig.controller.mediaSessionDidChange(musicSession(package: a))
        rig.controller.audioEvent(.outputStarted)
        rig.clearCalls()
        rig.controller.remoteCommand(.pause, for: card)
        #expect(rig.media.dispatchedTo.isEmpty)
    }

    @Test func aCommandWithNoCardIsForWhateverIsSelected() throws {
        let rig = try rigPlaying(a)
        rig.controller.mediaSessionDidChange(musicSession(package: b))
        rig.controller.remoteCommand(.pause)
        #expect(rig.media.dispatchedTo == [b])
    }

    @Test func aCommandForCardAThatWokeAPausedGuestIsNotReboundToB() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.timers.advance(by: 11)
        #expect(rig.controller.phase == .paused)
        let card = RemoteCardBinding(package: "com.example.music", run: rig.controller.guestRun)
        // Another session becomes the selected one before the command is taken.
        rig.controller.mediaSessionDidChange(musicSession(package: "com.example.other", state: 2))
        rig.clearCalls()
        rig.controller.remoteCommand(.play, for: card)
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.phase == .paused)
    }
}

// MARK: The host's Pause, to its end

/// A Pause the host asked for (a route lost, a call) is held to its deadline
/// and carried to the next edge, whatever the stream does meanwhile; a Play
/// that iOS authorised or the person asked for answers it.
@MainActor
struct PauseMediaFinalDeadlineTests {
    @Test func aStreamThatStopsAndStartsAgainDoesNotEscapeTheDeadline() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.audioEvent(.routeLost)
        rig.clearCalls()
        // The output is released at 7 s, so the guest is in its grace when the
        // 8 s deadline comes, and the sound restarts at 9 s: Android said
        // "playing" at every read.
        rig.timers.advance(by: 7)
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 1.5)
        #expect(rig.controller.phase == .paused, "the grace let a session that still plays go on")
        #expect(rig.calls.contains("quiesce(pause not obeyed,wait)"))
        rig.timers.advance(by: 1)
        rig.controller.audioEvent(.outputStarted)
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aCallThatBeginsInFrontOverASessionWithNoPauseIsNotKeptAtTheEdge() throws {
        let rig = try Rig()
        rig.play(musicSession(actions: [.play]))
        rig.controller.audioEvent(.interruptionBegan)
        #expect(!rig.calls.contains("dispatch(pause)"))
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(background,wait)"))
    }

    @Test func aShortCallThatPausedAndResumedAtOnceDoesNotPauseTheNextEdge() throws {
        let rig = try Rig()
        rig.play()
        // The call begins and ends between two readings of the session.
        rig.controller.audioEvent(.interruptionBegan)
        #expect(rig.calls.contains("dispatch(pause)"))
        rig.controller.audioEvent(.interruptionEnded(shouldResume: true))
        #expect(rig.calls.contains("dispatch(play)"))
        rig.timers.advance(by: 2)
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .media)
    }
}

// MARK: A stream that is started and handed nothing

/// A player says "playing" while its PCM stream drained: the stream stays
/// STARTED and no period reaches the output. The runtime counts that time
/// toward the 60 s silence tally and publishes SILENT, which ends what
/// qualifies for the keep whatever the session says.
@MainActor
struct PauseMediaDrainedStreamTests {
    @Test func aSessionThatSaysPlayingWhileTheStreamIsSilentIsPausedAfterTheGrace() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        #expect(rig.controller.phase == .media)
        // The stream is started and given nothing; Android says "playing" at
        // every read and the output is not yet reported silent.
        rig.timers.advance(by: 55)
        #expect(rig.controller.phase == .media)
        rig.clearCalls()
        // The runtime publishes SILENT, with the stream still STARTED.
        rig.controller.audioEvent(.silence)
        rig.timers.advance(by: 9)
        #expect(rig.controller.phase == .media, "the grace ended early")
        rig.timers.advance(by: 2)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(media ended,wait)"))
        // The readings go on saying "playing": nothing qualifies again until
        // sound is reported.
        rig.timers.advance(by: 60)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aSilentOutputIsNotKeptAtTheEdgeWhateverTheSessionSays() throws {
        let rig = try Rig()
        rig.play()
        rig.controller.audioEvent(.silence)
        rig.timers.advance(by: 20)
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(background,wait)"))
    }

    @Test func soundThatComesAfterTheSilenceInsideTheGraceKeepsTheGuest() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.timers.advance(by: 55)
        rig.controller.audioEvent(.silence)
        rig.timers.advance(by: 5)
        rig.controller.audioEvent(.sound)
        rig.timers.advance(by: 30)
        #expect(rig.controller.phase == .media)
    }
}

// MARK: A Play in the grace

/// The person presses Play while the guest is in the grace that the media's end
/// started and its vCPUs are throttled: a throttled guest needs time to start
/// its stream, so the Play lifts the throttle for the announced-sound bound and
/// restarts the grace, once.
@MainActor
struct PauseMediaPlayLiftTests {
    /// The person paused: the reading started a grace of 10 s, the stream
    /// stopped and was released, and the vCPUs are throttled 3 s after it.
    private func pausedInGrace() throws -> Rig {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: OutputState.stopWindow + 0.06)
        #expect(rig.controller.isThrottled)
        #expect(rig.controller.phase == .media)
        rig.clearCalls()
        return rig
    }

    /// The time the grace of `pausedInGrace` has run when the Play comes.
    private static let lateInTheGrace = 8.0 - OutputState.stopWindow - 0.06

    @Test func aPlayInTheGraceLiftsTheThrottleAndRestartsTheGrace() throws {
        let rig = try pausedInGrace()
        rig.timers.advance(by: Self.lateInTheGrace)
        rig.controller.remoteCommand(.play)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)"])
        // The grace of the media's end would have ended at 10 s.
        rig.timers.advance(by: 2.5)
        #expect(rig.controller.phase == .media)
        rig.timers.advance(by: 7.4)
        #expect(rig.controller.phase == .media)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
        // It runs 10 s from the Play.
        rig.timers.advance(by: 0.2)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(media ended,wait)"))
    }

    @Test func theLiftWithNoOutputStartEndsAtItsBoundAndTheThrottleReturns() throws {
        let rig = try pausedInGrace()
        rig.timers.advance(by: Self.lateInTheGrace)
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)"])
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound - 0.1)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)"])
        #expect(!rig.controller.isThrottled)
        rig.timers.advance(by: 0.2)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)", "throttle(true)"])
        #expect(rig.controller.isThrottled)
    }

    @Test func anOutputThatStartsInTheLiftKeepsTheGuestAndFlapsNothing() throws {
        let rig = try pausedInGrace()
        rig.timers.advance(by: Self.lateInTheGrace)
        rig.controller.remoteCommand(.play)
        rig.timers.advance(by: 1)
        rig.controller.mediaSessionDidChange(musicSession())
        rig.controller.audioEvent(.outputStarted)
        rig.timers.advance(by: 60)
        #expect(rig.controller.phase == .media)
        #expect(!rig.controller.isThrottled)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)", "task-end:media-grace"])
    }

    @Test func aPlayThatComesAfterTheGraceWasDueLeavesItToEnd() throws {
        let rig = try pausedInGrace()
        // The process was suspended: the grace's timer is due and has not run.
        rig.timers.now += 9
        rig.controller.remoteCommand(.play)
        #expect(!rig.calls.contains("throttle(false)"))
        // The timer that was due ends the grace; the Play moved nothing.
        rig.timers.advance(by: 0)
        #expect(rig.controller.phase == .paused)
        #expect(rig.calls.contains("quiesce(media ended,wait)"))
    }

    @Test func aRestartEndsAPlaysLiftInTheGrace() throws {
        let rig = try pausedInGrace()
        rig.controller.remoteCommand(.play)
        rig.timers.advance(by: 0.5)
        rig.clearCalls()
        rig.controller.guestDidRestart()
        #expect(rig.controller.isThrottled)
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound)
        #expect(rig.controller.isThrottled)
    }

    @Test func aReportInThePlaysLiftDoesNotEndItInTheGrace() throws {
        let rig = try pausedInGrace()
        rig.timers.advance(by: Self.lateInTheGrace)
        rig.controller.remoteCommand(.play)
        rig.timers.advance(by: 0.2)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.timers.advance(by: 0.8)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        #expect(!rig.controller.isThrottled)
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound - 1.0 + 0.1)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)", "throttle(true)"])
    }

    @Test func aSecondPlayInTheSameGraceRestartsNothing() throws {
        let rig = try pausedInGrace()
        rig.timers.advance(by: Self.lateInTheGrace)
        rig.controller.remoteCommand(.play)
        // The lift ended at 10 s; the person presses Play again.
        rig.timers.advance(by: 4)
        #expect(rig.controller.isThrottled)
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        // The throttle is lifted again for a fresh bound, and the grace is not.
        #expect(rig.calls == ["dispatch(play)", "throttle(false)"])
        rig.timers.advance(by: 5.9)
        #expect(rig.controller.phase == .media)
        rig.timers.advance(by: 0.2)
        // Ten seconds after the first Play, not after the second.
        #expect(rig.controller.phase == .paused)
    }

    @Test func aNewGraceCanBeRestartedAgain() throws {
        let rig = try pausedInGrace()
        rig.timers.advance(by: Self.lateInTheGrace)
        rig.controller.remoteCommand(.play)
        rig.timers.advance(by: 1)
        rig.controller.mediaSessionDidChange(musicSession())
        rig.controller.audioEvent(.outputStarted)
        rig.timers.advance(by: 11)
        #expect(rig.controller.phase == .media)
        // The person pauses again: a new grace, and its first Play restarts it.
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: 8)
        #expect(rig.controller.phase == .media)
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)"])
        rig.timers.advance(by: 9.9)
        #expect(rig.controller.phase == .media)
        rig.timers.advance(by: 0.2)
        #expect(rig.controller.phase == .paused)
    }

    @Test func tappingPlayCannotHoldTheGuestAwakeBeyondTwoGraces() throws {
        let rig = try pausedInGrace()
        // The first Play comes at the end of the first grace, and the person
        // goes on tapping every second; no sound ever comes.
        var elapsed = OutputState.stopWindow + 0.06
        rig.timers.advance(by: MediaRule.plainGrace - 0.5 - elapsed)
        elapsed = MediaRule.plainGrace - 0.5
        while rig.controller.phase == .media, elapsed < 60 {
            rig.controller.remoteCommand(.play)
            rig.timers.advance(by: 1)
            elapsed += 1
        }
        #expect(rig.controller.phase == .paused)
        #expect(elapsed <= 2 * MediaRule.plainGrace)
    }

    @Test func aGuestThatRestartsInTheRestartedGraceDoesNotLetAPlayRestartItAgain() throws {
        let rig = try pausedInGrace()
        rig.timers.advance(by: Self.lateInTheGrace)
        rig.controller.remoteCommand(.play)
        // The new kernel tells its session, which still says paused, and the
        // person presses Play again.
        rig.timers.advance(by: 1)
        rig.controller.guestDidRestart()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.timers.advance(by: 1)
        rig.controller.remoteCommand(.play)
        #expect(rig.calls.contains("dispatch(play)"))
        // Ten seconds after the first Play: the grace was restarted once.
        rig.timers.advance(by: 7.9)
        #expect(rig.controller.phase == .media)
        rig.timers.advance(by: 0.3)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aPauseAStopASkipAndTheToggleOfWhatPlaysLiftNothing() throws {
        for command in [RemoteCommand.pause, .stop, .nextTrack, .skipForward(seconds: 15)] {
            let rig = try pausedInGrace()
            rig.timers.advance(by: Self.lateInTheGrace)
            rig.controller.remoteCommand(command)
            #expect(!rig.calls.contains("throttle(false)"), "\(command)")
            #expect(rig.controller.isThrottled, "\(command)")
            // The grace is the media's, ending at 10 s.
            rig.timers.advance(by: 2.1)
            #expect(rig.controller.phase == .paused, "\(command)")
        }
        // A toggle of what plays asks for a Pause.
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.calls == ["dispatch(pause)"])
        #expect(!rig.controller.isThrottled)
    }

    @Test func aPlayTheSessionDoesNotOfferLiftsNothing() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(
            musicSession(state: AndroidPlayback.paused, actions: [.pause, .skipToNext]))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: 8)
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        rig.controller.remoteCommand(.togglePlayPause)
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.isThrottled)
        rig.timers.advance(by: 2.1)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aPlayThatWakesAPausedGuestIsTheWakesAndLiftsNothing() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.timers.advance(by: 11)
        #expect(rig.controller.phase == .paused)
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        rig.effects.pendingResume?()
        #expect(rig.calls.last == "dispatch(play)")
        #expect(!rig.calls.contains("throttle(false)"))
    }

    @Test func aPlayInAGraceThatTheGuestEndedLiftsNothing() throws {
        // A guest that keeps its media plays already.
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        #expect(rig.calls == ["dispatch(play)"])
        rig.timers.advance(by: 30)
        #expect(rig.calls == ["dispatch(play)"])
    }
}

// MARK: The raise of the vCPUs' quality of service

/// The vCPUs run at the user-initiated quality of service exactly while the
/// throttle is lifted for a guest that runs unseen: it is asked after the
/// throttle's end and before the throttle's start, and ends before the guest is
/// quiesced, returned to the foreground or ended.
@MainActor
struct PauseMediaBoostTests {
    @Test func soundAtTheEdgeRaisesTheVcpusAndTheReturnGivesThemBack() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        #expect(rig.lift == ["boost(true)"])
        #expect(rig.controller.isBoosted && !rig.controller.isThrottled)
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.lift == ["boost(false)"])
        #expect(!rig.controller.isBoosted)
    }

    @Test func silenceEndsTheRaiseBeforeTheThrottleAndSoundBringsBackTheRaiseAfterTheThrottlesEnd() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.silence)
        #expect(rig.lift == ["boost(false)", "throttle(true)"])
        #expect(rig.controller.isThrottled && !rig.controller.isBoosted)
        rig.controller.audioEvent(.sound)
        #expect(rig.lift == ["boost(false)", "throttle(true)", "throttle(false)", "boost(true)"])
        #expect(!rig.controller.isThrottled && rig.controller.isBoosted)
    }

    /// The page cache is trimmed with the measures and for as long as they
    /// stand, as it was before the raise: the throttle's start and end during a
    /// stay, which the sound decides, ask no trim, and the return asks it off.
    @Test func theTrimStandsWithTheMeasuresWhateverTheSoundDoes() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        let trimAndThrottle = { rig.calls.filter { $0.hasPrefix("trim") || $0.hasPrefix("throttle") } }
        #expect(trimAndThrottle() == ["trim(true)"])
        rig.clearCalls()
        rig.controller.audioEvent(.silence)
        #expect(trimAndThrottle() == ["throttle(true)"])
        rig.controller.audioEvent(.sound)
        #expect(trimAndThrottle() == ["throttle(true)", "throttle(false)"])
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(trimAndThrottle() == ["trim(false)"])
    }

    @Test func aThrottledGuestIsNeverRaised() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.standby()
        rig.clearCalls()
        rig.timers.advance(by: 0.5)
        #expect(rig.controller.isThrottled && !rig.controller.isBoosted)
        #expect(rig.lift.isEmpty)
        // A guest that never played behind the edge is throttled and not raised.
        let silent = try Rig()
        silent.controller.didEnterBackground()
        #expect(!silent.lift.contains("boost(true)"))
    }

    @Test func theRaiseEndsBeforeTheQuiesce() throws {
        // Sound stops: the grace throttles, and the quiesce follows it; the raise
        // has long ended. Every other way to a quiesce is held to the same by the
        // model (`MediaModelTests`, I2).
        let quiesced = try Rig()
        quiesced.leaveWhilePlaying()
        quiesced.standby()
        quiesced.clearCalls()
        quiesced.timers.advance(by: 10.1)
        let order = quiesced.lift
        let quiesce = try #require(order.firstIndex(of: "quiesce"))
        #expect(!order[..<quiesce].contains("boost(true)"))
        #expect(!quiesced.controller.isBoosted)
    }

    @Test func aGuestThatEndsOrRestartsLeavesNothingRaised() throws {
        let ended = try Rig()
        ended.leaveWhilePlaying()
        ended.clearCalls()
        ended.controller.guestDidEnd()
        #expect(ended.lift == ["boost(false)"])
        #expect(!ended.controller.isBoosted)
        // The new kernel's vCPUs have no raise: the old one ends before the
        // throttle that the restart applies again.
        let restarted = try Rig()
        restarted.leaveWhilePlaying()
        restarted.clearCalls()
        restarted.controller.guestDidRestart()
        #expect(restarted.lift == ["boost(false)", "throttle(true)"])
        #expect(!restarted.controller.isBoosted)
    }

    @Test func aGuestInTheForegroundIsNeverRaised() throws {
        let rig = try Rig()
        rig.play()
        #expect(rig.lift.isEmpty)
        #expect(!rig.controller.isBoosted)
    }
}
