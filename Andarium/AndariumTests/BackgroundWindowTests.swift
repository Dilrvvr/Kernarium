// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// What the device offers is the rule on what the system says: the window where
/// the system can show one.
@MainActor
struct BackgroundWindowSupportTests {
    @Test func theHostsPictureInPictureIsWhatTheSystemSays() {
        let host = AppEntry.hostDevice()
        #expect(host.supportsPictureInPicture == GuestPictureInPicture.isSupported)
        #expect((host.idiom == .mac) == ProcessInfo.processInfo.isiOSAppOnMac)
    }
}

/// The free space is read while the guest runs in front, behind the screen for
/// its media and for the window; a paused guest needs none.
struct BackgroundWindowSpaceWatchTests {
    private func watches(
        _ phase: PauseController.Phase, runActive: Bool = true, normalRun: Bool = true, booted: Bool = true,
        holdsStill: Bool = false
    ) -> Bool {
        LiveRuntime.watchesSpace(
            runActive: runActive, normalRun: normalRun, booted: booted, holdsStill: holdsStill, phase: phase)
    }

    @Test func everyPhaseThatRunsTheGuestIsWatched() {
        for phase in [PauseController.Phase.foreground, .media, .pictureInPicture] {
            #expect(watches(phase), "\(phase)")
        }
        #expect(!watches(.paused))
    }

    @Test func nothingIsWatchedBeforeTheBootOutsideANormalRunOrOverAGuestThatHoldsStill() {
        for phase in [PauseController.Phase.foreground, .media, .pictureInPicture] {
            #expect(!watches(phase, runActive: false), "\(phase)")
            #expect(!watches(phase, normalRun: false), "\(phase)")
            #expect(!watches(phase, booted: false), "\(phase)")
            #expect(!watches(phase, holdsStill: true), "\(phase)")
        }
    }
}

// MARK: Fakes

@MainActor
private final class Calls {
    var entries: [String] = []
}

/// What the policy does at each edge; the calls are recorded in order.
@MainActor
private final class PolicyEffects: PauseEffects, MediaBackgroundEffects {
    let calls: Calls
    init(_ calls: Calls) { self.calls = calls }

    func holdGuestGPU() { calls.entries.append("hold") }
    func releaseGuestGPU() { calls.entries.append("release") }
    func flushGuest(until deadline: DispatchTime?) { calls.entries.append("flush") }
    func quiesceGuest(reason: String, until deadline: DispatchTime?) { calls.entries.append("quiesce \(reason)") }
    func settleHostForTermination(until deadline: DispatchTime?) { calls.entries.append("settle-host") }
    func resumeGuest(finished: @escaping @MainActor () -> Void) {
        calls.entries.append("resume")
        finished()
    }
    func suspendGuestResident(reason: String, finished: @escaping @MainActor () -> Void) {
        calls.entries.append("suspend \(reason)")
        finished()
    }
    func guestProcessorTime() async -> UInt64? { 5 }

    var display: Bool? = true
    func armGuestGPUHold(after seconds: TimeInterval) {}
    func holdGuestGPUWhenIdle(quiet: TimeInterval) { calls.entries.append("hold-when-idle") }
    var guestDisplayActive: Bool? { display }
    func pressPowerKey() {
        calls.entries.append("power")
        display = !(display ?? true)
    }
    func waitForGuestDisplayOff(until deadline: DispatchTime) -> Bool { display == false }
    func setPageCacheTrimming(_ enabled: Bool) {}
    func setBackgroundThrottle(_ enabled: Bool) {}
    func setBackgroundBoost(_ raised: Bool) {}
    func setMicrophoneClosed(_ closed: Bool) {}
    func setAudioBackground(_ mode: AudioBackground) {}
    func setMediaSessionPaused(_ paused: Bool) {}
    func stopPictureInPicture() { calls.entries.append("stop window") }
    func dispatchMedia(_ op: AndroidMediaOp, package: String) {}
}

/// A window that iOS shows late, or not at all, reaches the policy as an input
/// of its own: with no window to show, the guest was paused at the edge, and the
/// window's edges change nothing.
@MainActor
struct BackgroundWindowTests {
    private let calls = Calls()
    private let background: LiveBackground
    private let controller: PauseController

    init() throws {
        background = LiveBackground()
        let effects = PolicyEffects(calls)
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-window-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let marker = PauseMarker(url: directory.appendingPathComponent("pause.json"))
        let background = background
        controller = PauseController(
            effects: effects, marker: marker, spaceWait: { _ in },
            media: MediaBackground(
                effects: effects, mode: { .pictureInPicture }, run: { MediaRunConditions() },
                window: { background.windowState }))
        controller.guestDidStart()
        background.pause = controller
    }

    @Test func theWindowsEdgesReachThePolicy() {
        // No window can show in a test: the guest is paused at the edge, and
        // the window's late edges change nothing.
        controller.didEnterBackground()
        #expect(background.windowState == .none)
        calls.entries.removeAll()
        background.pictureInPictureDidStart()
        background.pictureInPictureDidStop()
        background.pictureInPictureDidFailToStart()
        #expect(calls.entries.isEmpty)
    }
}
