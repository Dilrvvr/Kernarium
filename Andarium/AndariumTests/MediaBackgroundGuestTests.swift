// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import GuestHostCore
import MediaPlayer
import Testing
import UIKit
@testable import Andarium

/// Android's media kept playing behind the screen, on a real guest through the
/// application's own lifecycle edges, posted as UIKit posts them. Opt in with
///
///     TEST_RUNNER_ANDARIUM_MEDIA_BACKGROUND_TESTS=1 \
///         TEST_RUNNER_ANDARIUM_GUEST_INSTANCE=<test instance> \
///         xcodebuild test -scheme Andarium -destination 'platform=iOS Simulator,id=<simulator>' \
///         -only-testing:AndariumTests/MediaBackgroundGuestTests
///
/// The class touches a guest only when the run names an isolated test
/// instance (`ANDARIUM_GUEST_INSTANCE`, as the launch parses it): its cases
/// set the guest's background choice, start it, and write Android's set-up
/// flags, which no person's own guest may ever receive. Without one, a case
/// does nothing and says so.
///
/// The two modes are offered unless the launch turns them off
/// (`ANDARIUM_BACKGROUND_MODES=off`), so each case that keeps a guest running
/// turns them on in its model, whatever the launch says.
///
/// The image's music player plays a tone the test writes to the guest's
/// storage. The accepted image carries the media reader tool (every release
/// from r30 on), so each case states what its model says of the passthrough:
/// the cases of the edge say it is offered and read through `DumpMediaSource`,
/// which is how these tests see Android's session, and the test of the gate
/// says it is not, as the model of an image without the tool has it. The one
/// case of the tool (`theMediaReaderToolOfTheImageGivesTheSessionItsPictureAndSeeking`,
/// opt in with `TEST_RUNNER_ANDARIUM_MEDIA_BRIDGE_TESTS=1`) needs an image that
/// carries it. A fresh test instance has not finished Android's setup, and
/// Android drops media keys until it has (`playTone` completes it), so a
/// command from iOS reaches the player only then. What proves a guest is kept
/// is that it answers adb and its CPU time goes on while the application is
/// away; what proves one is held is that nothing answers and the CPU time
/// stands still.
///
/// A Simulator run is silent: the scheme asks the runtime for its null audio
/// output, whose activity events, which are what these tests read, are the real
/// output's. A run on a device plays on the device.
@Suite(.serialized)
@MainActor
struct MediaBackgroundGuestTests {
    /// Whether the run names an isolated test instance, parsed as the launch
    /// parses it: a malformed name is none.
    private static var isolatedInstance: Bool {
        AppEntry.fromArguments().overrides.instance != nil
    }

    /// Whether a case behind `switchName` may touch a guest: its switch is on
    /// and the run names an isolated instance. A run that asks for a case but
    /// names no instance says that nothing ran.
    private static func optedIn(_ switchName: String) -> Bool {
        guard ProcessInfo.processInfo.environment[switchName] == "1" else { return false }
        guard isolatedInstance else {
            print("MEDIA_BG: \(switchName)=1 without an isolated test instance (ANDARIUM_GUEST_INSTANCE): no guest was touched")
            return false
        }
        return true
    }

    private static var enabled: Bool { optedIn("ANDARIUM_MEDIA_BACKGROUND_TESTS") }

    private static var bridgeEnabled: Bool { optedIn("ANDARIUM_MEDIA_BRIDGE_TESTS") }

    /// The case of the held GPU (`aHeldGPUDoesNotStallAndroidsUIWhileMediaKeepsPlaying`)
    /// has its own switch, since it stays a minute and a half in the
    /// background; the opt-in above does not run it.
    private static var gpuHoldEnabled: Bool { optedIn("ANDARIUM_GPU_HOLD_TESTS") }

    /// The long stay of the same case (`aLongStayWithTheGPUHeldLeavesAndroidsUIAlone`)
    /// has its own: it takes a quarter of an hour or more.
    private static var longStayEnabled: Bool { optedIn("ANDARIUM_MEDIA_LONG_STAY") }

    /// How long the long stay lasts, in seconds (900 to 1,200, 1,020 by
    /// default).
    private static var longStaySeconds: Int {
        let seconds = ProcessInfo.processInfo.environment["ANDARIUM_MEDIA_LONG_STAY_SECONDS"].flatMap { Int($0) } ?? 1020
        return min(max(seconds, 900), 1200)
    }

    /// How long the case of the held GPU stays away, in seconds (60 to 600).
    private static var gpuHoldSeconds: Int {
        let seconds = ProcessInfo.processInfo.environment["ANDARIUM_GPU_HOLD_SECONDS"].flatMap { Int($0) } ?? 75
        return min(max(seconds, 60), 600)
    }

    private static let player = "org.lineageos.twelve"
    private static let tone = "/sdcard/Music/probe-tone.wav"
    /// What the guest's own setup would have set, so that Android takes media
    /// keys from the test's instance (the same two settings the Files cases
    /// of `GuestFilesGuestTests` put).
    private static let completeSetup = "settings put global device_provisioned 1; settings put secure user_setup_complete 1"

    /// A reader that sees no session whatever plays: the case of a game, whose
    /// sound reaches the output with no media session behind it.
    private final class NoSession: MediaSource, @unchecked Sendable {
        func read() async throws -> MediaReading { MediaReading(outcome: .session(nil)) }
        func send(_ op: AndroidMediaOp, to package: String) async throws -> MediaSendResult { .noSuchSession }
    }

    // MARK: The cases

    @Test(.timeLimit(.minutes(30)))
    func mediaThatPlaysKeepsTheGuestRunningBehindTheScreenAndIOSControlsIt() async throws {
        guard Self.enabled else { return }
        var runtime: LiveRuntime?
        var offered = false
        defer { Self.restore(runtime, offered: offered) }
        try await withAndroidGuest(cleanupCommand: Self.cleanup, prepare: { model in
            offered = model.mediaPassthroughOffered
            model.mediaPassthroughOffered = true
            model.backgroundModes = .on
            model.guest?.background = .media
            runtime = try #require(model.driver as? LiveRuntime)
            runtime?.makeMediaSource = { DumpMediaSource(shell: AdbGuestShell(operations: $0)) }
        }) { model, operations in
            let runtime = try #require(runtime)
            let driver = try #require(model.driver)
            try await Self.playTone(operations)
            // The channel reads the session when the output starts: the host
            // knows what plays before the person leaves.
            let seen = await Self.eventually(.seconds(60)) { runtime.pause.mediaState.session?.package == Self.player }
            if !seen { await Self.diagnose(operations) }
            try #require(seen, "no session of \(Self.player): \(String(describing: runtime.pause.mediaState)) \(Self.soundState())")
            #expect(runtime.pause.mediaState.session?.isPlaying == true)
            print("MEDIA_BG: the host reads \(String(describing: runtime.pause.mediaState.session?.title))")
            try await Self.requireSound(runtime)

            Self.leave()
            try #require(
                await Self.eventually(.seconds(60)) { runtime.pause.phase == .media },
                "the guest was not kept: \(runtime.pause.phase) \(Self.soundState())")
            let kept = try await Self.cpuAdvance(driver, over: .seconds(3))
            let answered = try? await operations.shell("echo kept", limit: .seconds(20))
            print("MEDIA_BG: guest CPU while kept: \(kept / 1_000_000) ms in 3 s, answered: \(answered?.text ?? "nothing")")
            #expect(kept > 0, "the kept guest's CPU time stands still")
            #expect(answered?.text.contains("kept") == true, "the kept guest answers nothing")

            // iOS shows the card, and Pause from iOS reaches Android's session:
            // the player stops playing (it may drop its session, as the
            // image's player does), and the guest pauses once the media has
            // ended.
            try #require(
                await Self.eventually(.seconds(30)) { MPNowPlayingInfoCenter.default().nowPlayingInfo != nil },
                "no Now Playing card")
            let info = try #require(MPNowPlayingInfoCenter.default().nowPlayingInfo)
            print("MEDIA_BG: card: \(String(describing: runtime.media.nowPlaying?.current)); info keys \(info.keys.sorted())")
            #expect(info[MPMediaItemPropertyTitle] as? String == "probe-tone")
            runtime.pause.remoteCommand(.pause)
            let stopped = await Self.eventually(.seconds(60)) {
                runtime.pause.mediaState.session?.isPlaying != true
            }
            print("MEDIA_BG: after Pause: \(String(describing: runtime.pause.mediaState.session)) \(runtime.pause.phase)")
            if !stopped { await Self.diagnose(operations) }
            try #require(stopped, "Pause did not reach Android: \(String(describing: runtime.pause.mediaState.session))")
            try #require(
                await Self.eventually(.seconds(120)) { runtime.pause.phase == .paused },
                "the guest was not paused after the media ended: \(runtime.pause.phase)")

            // The person returns: the guest is in the foreground and answers.
            Self.returnToForeground()
            try #require(
                await Self.eventually(.seconds(60)) { runtime.pause.phase == .foreground },
                "no foreground: \(runtime.pause.phase)")
            let back = try await operations.shell("echo back", limit: .seconds(20))
            #expect(back.text.contains("back"))
            // What iOS showed is gone with the media's last claim on the screen
            // only when the media stops; a foreground run shows the card still.
            print("MEDIA_BG: kept behind the screen and back in the foreground")
        }
    }

    @Test(.timeLimit(.minutes(30)))
    func soundWithNoMediaSessionDoesNotKeepTheGuest() async throws {
        guard Self.enabled else { return }
        var runtime: LiveRuntime?
        var offered = false
        defer { Self.restore(runtime, offered: offered) }
        try await withAndroidGuest(cleanupCommand: Self.cleanup, prepare: { model in
            offered = model.mediaPassthroughOffered
            model.mediaPassthroughOffered = true
            model.backgroundModes = .on
            model.guest?.background = .media
            runtime = try #require(model.driver as? LiveRuntime)
            runtime?.makeMediaSource = { _ in NoSession() }
        }) { model, operations in
            let runtime = try #require(runtime)
            let driver = try #require(model.driver)
            try await Self.playTone(operations)
            try await Self.requireSound(runtime)
            Self.leave()
            try #require(
                await Self.eventually(.seconds(90)) { runtime.pause.phase == .paused },
                "the guest was not paused: \(runtime.pause.phase) \(Self.soundState())")
            try await Self.expectStopped(driver)
            #expect(MPNowPlayingInfoCenter.default().nowPlayingInfo == nil)
            Self.returnToForeground()
            try #require(
                await Self.eventually(.seconds(90)) { runtime.pause.phase == .foreground },
                "no foreground: \(runtime.pause.phase)")
            let back = try await operations.shell("echo back", limit: .seconds(60))
            #expect(back.text.contains("back"))
        }
    }

    @Test(.timeLimit(.minutes(30)))
    func anImageWithoutTheMediaBridgeHidesEverythingAndPausesAtTheEdge() async throws {
        guard Self.enabled else { return }
        var runtime: LiveRuntime?
        var offered = false
        defer { Self.restore(runtime, offered: offered) }
        try await withAndroidGuest(cleanupCommand: Self.cleanup, prepare: { model in
            // The model of an image whose manifest says no bridge, which the
            // staged image no longer is: no client exists. The person's
            // choice is Media.
            offered = model.mediaPassthroughOffered
            model.mediaPassthroughOffered = false
            model.backgroundModes = .on
            model.guest?.background = .media
            runtime = try #require(model.driver as? LiveRuntime)
        }) { model, operations in
            let runtime = try #require(runtime)
            let driver = try #require(model.driver)
            #expect(!model.mediaPassthroughOffered)
            #expect(runtime.effectiveBackgroundMode == .pause)
            // The audio-session observer exists on every image (it is no part
            // of the passthrough; `LiveMediaGateTests`): the reader, the
            // channel and the card are not.
            #expect(!runtime.media.active && runtime.media.channel == nil)
            #expect(runtime.media.session != nil)
            try await Self.playTone(operations)
            try await Self.requireSound(runtime)
            Self.leave()
            try #require(
                await Self.eventually(.seconds(90)) { runtime.pause.phase == .paused },
                "the guest was not paused: \(runtime.pause.phase) \(Self.soundState())")
            try await Self.expectStopped(driver)
            // No card, no controls, no reader.
            #expect(MPNowPlayingInfoCenter.default().nowPlayingInfo == nil)
            #expect(!runtime.media.active)
            Self.returnToForeground()
            try #require(
                await Self.eventually(.seconds(90)) { runtime.pause.phase == .foreground },
                "no foreground: \(runtime.pause.phase)")
            let back = try await operations.shell("echo back", limit: .seconds(60))
            #expect(back.text.contains("back"))
        }
    }

    /// Media keeps playing behind the screen while the host holds the guest's
    /// GPU, and Android's own UI processes do what they do with the screen
    /// off: their memory is trimmed, which ends in a `glFinish` on their
    /// render thread. That waits for the host's answer to a fence, which the
    /// host gives while the GPU is held for what needs none of it. A render
    /// thread of SystemUI or the launcher parked in the fence wait at the end
    /// of the stay (read as `dumpsys gfxinfo` of the process timing out,
    /// because the process's main thread asks its render thread and waits;
    /// the shell cannot read a thread's kernel wait) fails the case, as do
    /// the two processes replaced, a new crash or ANR record, and a return
    /// that does not draw the screen that was in front.
    ///
    /// It needs `TEST_RUNNER_ANDARIUM_GPU_HOLD_TESTS=1` (not the other
    /// opt-in), and `TEST_RUNNER_ANDARIUM_GPU_HOLD_SECONDS` (60 to 600, 75 by
    /// default) is the length of the stay. A host that logs what its gate
    /// held, as it arrived and as it opens, runs with
    /// `TEST_RUNNER_UML_GPU_HELD_REQUEST_LOG=1`; the lines carry the time of
    /// day, as this case's do. The host's own errors (`Virtio-GPU renderer
    /// submit failed`, `Virtio-GPU held replay`) are in the run's log, which
    /// the run reads for them.
    @Test(.timeLimit(.minutes(30)))
    func aHeldGPUDoesNotStallAndroidsUIWhileMediaKeepsPlaying() async throws {
        guard Self.gpuHoldEnabled else { return }
        try await heldGPUStay(seconds: Self.gpuHoldSeconds, retrigger: false)
    }

    /// The same, for a quarter of an hour or more, with the memory pressure
    /// raised again at a third and two thirds of the stay (`am` refuses a trim
    /// level that is not higher than the one set): Android's own garbage
    /// collection and its minute ticks reach the render threads on their own
    /// over such a stay, which a minute and a half skips, and the commands
    /// the host keeps meanwhile stay within its bounds.
    @Test(.timeLimit(.minutes(45)))
    func aLongStayWithTheGPUHeldLeavesAndroidsUIAlone() async throws {
        guard Self.longStayEnabled else { return }
        try await heldGPUStay(seconds: Self.longStaySeconds, retrigger: true)
    }

    private func heldGPUStay(seconds stayLength: Int, retrigger: Bool) async throws {
        var runtime: LiveRuntime?
        var offered = false
        defer { Self.restore(runtime, offered: offered) }
        try await withAndroidGuest(cleanupCommand: Self.cleanup, prepare: { model in
            offered = model.mediaPassthroughOffered
            model.mediaPassthroughOffered = true
            model.backgroundModes = .on
            model.guest?.background = .media
            runtime = try #require(model.driver as? LiveRuntime)
            runtime?.makeMediaSource = { DumpMediaSource(shell: AdbGuestShell(operations: $0)) }
        }) { model, operations in
            let runtime = try #require(runtime)
            let driver = try #require(model.driver)
            try await Self.playTone(operations, lasting: max(600, stayLength + 300))
            try await Self.requireSound(runtime)

            // A screen the return must draw again: the player's, in front.
            let screenBefore = try await Self.screen(operations)
            Self.say("in front: \(screenBefore)")
            try #require(screenBefore.component.contains(Self.player) && screenBefore.pngBytes > 4096,
                         "the player is not drawn in front: \(screenBefore)")

            // What the two processes and the crash records look like in front.
            let identity = try await operations.shell("id; getprop ro.build.type; getprop ro.debuggable", limit: .seconds(30))
            Self.say("shell is \(identity.text.replacingOccurrences(of: "\n", with: " | "))")
            let before = try await Self.uiState(operations)
            let answeringBefore = try await Self.renderThreadsAnswer(operations)
            Self.say("in front: \(before); render threads answer: \(answeringBefore)")
            try #require(before.pids.count == Self.uiPackages.count, "SystemUI and the launcher are not both running: \(before)")

            let left = ContinuousClock.now
            Self.leave()
            try #require(
                await Self.eventually(.seconds(60)) { runtime.pause.phase == .media },
                "the guest was not kept: \(runtime.pause.phase) \(Self.soundState())")
            let framesAtLeave = try await driver.readStatistics()?.presentedFrames ?? 0
            Self.say("kept at +\(Self.seconds(since: left)) s, screen off, \(framesAtLeave) frames presented")
            try await Task.sleep(for: .seconds(5))
            Self.say("+\(Self.seconds(since: left)) s: \(try await Self.uiState(operations)); render threads answer: \(try await Self.renderThreadsAnswer(operations))")

            // What Android does with the screen off and the UI hidden. Each
            // trigger is looked at for a while; the first that parks a render
            // thread is the one that counts, and the stay goes on regardless.
            // (`am send-trim-memory` refuses a background level for these two
            // processes, which Android counts as foreground, and takes a
            // running one.)
            var parkedBy: String?
            let triggers: [(String, String)] = [
                ("am send-trim-memory RUNNING_CRITICAL (SystemUI, launcher)",
                 Self.uiPackages.map { "am send-trim-memory --user 0 \($0) RUNNING_CRITICAL 2>&1" }.joined(separator: "; ")),
                ("am memory-factor set CRITICAL, then reset",
                 "am memory-factor set CRITICAL 2>&1; sleep 4; am memory-factor reset 2>&1"),
                ("am send-trim-memory RUNNING_LOW (SystemUI, launcher)",
                 Self.uiPackages.map { "am send-trim-memory --user 0 \($0) RUNNING_LOW 2>&1" }.joined(separator: "; ")),
            ]
            for (name, command) in triggers where parkedBy == nil {
                let fired = ContinuousClock.now
                Self.say("trigger \"\(name)\" at +\(Self.seconds(since: left)) s")
                let result = try await operations.shell(command, limit: .seconds(60))
                Self.say("trigger \"\(name)\" done: rc \(String(describing: result.exitCode)) \(result.text.replacingOccurrences(of: "\n", with: " | "))")
                let deadline = fired + .seconds(24)
                while ContinuousClock.now < deadline, parkedBy == nil {
                    try await Task.sleep(for: .seconds(2))
                    let answering = try await Self.renderThreadsAnswer(operations)
                    Self.say("+\(Self.seconds(since: fired)) s after the trigger: render threads answer: \(answering)")
                    if answering.values.contains(false) { parkedBy = name }
                }
                if parkedBy == nil { Self.say("nothing parked within 24 s of \"\(name)\"") }
            }

            // The rest of the stay, looked at every ten seconds.
            let stay = Duration.seconds(stayLength)
            var retriggered = 0
            var parkedDuring: [String] = []
            while ContinuousClock.now - left < stay {
                try await Task.sleep(for: .seconds(10))
                Self.say("+\(Self.seconds(since: left)) s: \(try await Self.uiState(operations))")
                // The long stay sends the trims again, and looks at the render
                // threads once a minute: a thread that is parked for good is
                // parked at two looks.
                let elapsed = Self.seconds(since: left)
                if retrigger, retriggered < 2, elapsed >= stayLength * (retriggered + 1) / 3 {
                    retriggered += 1
                    let result = try await operations.shell(triggers[1].1, limit: .seconds(60))
                    Self.say("trigger again at +\(elapsed) s: rc \(String(describing: result.exitCode)) \(result.text.replacingOccurrences(of: "\n", with: " | "))")
                }
                if retrigger, elapsed % 60 < 10 {
                    let answering = try await Self.renderThreadsAnswer(operations)
                    Self.say("+\(Self.seconds(since: left)) s: render threads answer: \(answering)")
                    if answering.values.contains(false) { parkedDuring.append("+\(elapsed) s \(answering)") }
                }
            }
            #expect(parkedDuring.isEmpty, "a render thread did not answer during the stay: \(parkedDuring)")
            // Parked at two looks, a few seconds apart: not a call that took a moment.
            let atEnd = try await Self.renderThreadsAnswer(operations)
            try await Task.sleep(for: .seconds(3))
            let atEndLater = try await Self.renderThreadsAnswer(operations)
            let stuck = atEnd.filter { !$0.value && atEndLater[$0.key] == false }.keys.sorted()
            Self.say("end of the stay at +\(Self.seconds(since: left)) s: render threads answer \(atEnd), then \(atEndLater); parked at both: \(stuck); first parked by: \(parkedBy ?? "no trigger of the case")")
            #expect(stuck.isEmpty, "render threads parked in the fence wait at the end of the stay (first parked by \(parkedBy ?? "no trigger of the case")): \(stuck)")

            // The return: Android wakes, and draws.
            Self.returnToForeground()
            try #require(
                await Self.eventually(.seconds(60)) { runtime.pause.phase == .foreground },
                "no foreground: \(runtime.pause.phase)")
            var frames = framesAtLeave
            let deadline = ContinuousClock.now + .seconds(60)
            while ContinuousClock.now < deadline {
                frames = try await driver.readStatistics()?.presentedFrames ?? frames
                if frames >= framesAtLeave + 10 { break }
                try await Task.sleep(for: .seconds(2))
            }
            // The screen that was in front is drawn again, not a black or a stale one.
            try await Task.sleep(for: .seconds(3))
            let screenAfter = try await Self.screen(operations)
            Self.say("after the return: \(screenAfter)")
            #expect(screenAfter.component == screenBefore.component,
                    "the screen in front after the return is not the one before: \(screenBefore) -> \(screenAfter)")
            #expect(screenAfter.pngBytes > 4096 && screenAfter.pngBytes * 2 > screenBefore.pngBytes
                        && screenAfter.pngBytes < screenBefore.pngBytes * 2,
                    "the screen after the return does not look as the one before: \(screenBefore) -> \(screenAfter)")
            let wake = try await operations.shell("dumpsys power | grep -E 'mWakefulness='", limit: .seconds(60))
            Self.say("after the return: presented frames \(framesAtLeave) -> \(frames); \(wake.text.replacingOccurrences(of: "\n", with: " | "))")
            #expect(frames >= framesAtLeave + 10, "the return to the front drew \(frames - framesAtLeave) frames in 60 s")

            let after = try await Self.uiState(operations)
            let answeringAfter = try await Self.renderThreadsAnswer(operations)
            Self.say("after the return: \(after); render threads answer: \(answeringAfter)")
            #expect(answeringAfter.values.allSatisfy { $0 }, "a render thread does not answer after the return: \(answeringAfter)")
            #expect(after.pids == before.pids, "SystemUI or the launcher was replaced: \(before.pids) -> \(after.pids)")
            #expect(after.crashRecords == before.crashRecords && after.crashEvents == before.crashEvents,
                    "new crash or ANR records: \(before.crashRecords) / \(before.crashEvents) -> \(after.crashRecords) / \(after.crashEvents)")
        }
    }

    /// A client of the guest that starts while the GPU is held (the image's
    /// EGL probe, which creates a context and draws) and then the trim of
    /// SystemUI's and the launcher's render threads, whose `glFinish` at a
    /// context's teardown is what an app's finalizer waits for (a person's
    /// phone lost an app to that wait). Both render threads answer within two
    /// seconds of the trim, the probe finishes at the return, and the two
    /// processes are not replaced. A client's request the host cannot answer
    /// while it holds the GPU waits behind the ones it can, not the other way
    /// round.
    ///
    /// It needs `TEST_RUNNER_ANDARIUM_GPU_HOLD_TESTS=1`.
    @Test(.timeLimit(.minutes(15)))
    func aClientStartedWhileTheGPUIsHeldDoesNotKeepTheRenderThreadsWaiting() async throws {
        guard Self.gpuHoldEnabled else { return }
        var runtime: LiveRuntime?
        var offered = false
        defer { Self.restore(runtime, offered: offered) }
        try await withAndroidGuest(cleanupCommand: Self.cleanup, prepare: { model in
            offered = model.mediaPassthroughOffered
            model.mediaPassthroughOffered = true
            model.backgroundModes = .on
            model.guest?.background = .media
            runtime = try #require(model.driver as? LiveRuntime)
            runtime?.makeMediaSource = { DumpMediaSource(shell: AdbGuestShell(operations: $0)) }
        }) { model, operations in
            let runtime = try #require(runtime)
            try await Self.playTone(operations)
            try await Self.requireSound(runtime)
            let before = try await Self.uiState(operations)
            let answeringBefore = try await Self.renderThreadsAnswer(operations)
            Self.say("in front: \(before); render threads answer: \(answeringBefore)")
            try #require(before.pids.count == Self.uiPackages.count, "SystemUI and the launcher are not both running: \(before)")

            Self.leave()
            try #require(
                await Self.eventually(.seconds(60)) { runtime.pause.phase == .media },
                "the guest was not kept: \(runtime.pause.phase) \(Self.soundState())")
            try await Task.sleep(for: .seconds(8))

            // The client starts, as an app does while the screen is off, and
            // its first requests reach the held GPU.
            let probeOutput = "/data/local/tmp/egl-probe.out"
            let started = try await operations.shell(
                "rm -f \(probeOutput); (nohup sh -c 'kernarium_egl_configs > \(probeOutput) 2>&1; echo rc=$? >> \(probeOutput)' > /dev/null 2>&1 &); sleep 1; echo started",
                limit: .seconds(30))
            try #require(started.text.contains("started"), "the probe did not start: \(started.text)")
            try await Task.sleep(for: .seconds(5))

            // The trim a stopped app gets, and the two seconds a render thread has.
            let trim = Self.uiPackages.map { "am send-trim-memory --user 0 \($0) RUNNING_CRITICAL 2>&1" }.joined(separator: "; ")
            let trimmed = try await operations.shell(trim, limit: .seconds(60))
            Self.say("trim: rc \(String(describing: trimmed.exitCode)) \(trimmed.text.replacingOccurrences(of: "\n", with: " | "))")
            try await Task.sleep(for: .seconds(2))
            let answering = try await Self.renderThreadsAnswer(operations)
            Self.say("2 s after the trim: render threads answer: \(answering)")
            #expect(answering.count == Self.uiPackages.count && answering.values.allSatisfy { $0 },
                    "a render thread waits for the held GPU after the trim: \(answering)")
            // Not a call that took a moment: it answers again a few seconds later.
            try await Task.sleep(for: .seconds(3))
            let answeringLater = try await Self.renderThreadsAnswer(operations)
            Self.say("5 s after the trim: render threads answer: \(answeringLater)")
            #expect(answeringLater.count == Self.uiPackages.count && answeringLater.values.allSatisfy { $0 },
                    "a render thread waits for the held GPU five seconds after the trim: \(answeringLater)")

            // The return: the probe finishes, and nothing was replaced.
            Self.returnToForeground()
            try #require(
                await Self.eventually(.seconds(60)) { runtime.pause.phase == .foreground },
                "no foreground: \(runtime.pause.phase)")
            var output = ""
            let deadline = ContinuousClock.now + .seconds(60)
            while ContinuousClock.now < deadline {
                output = try await operations.shell("cat \(probeOutput)", limit: .seconds(30)).text
                if output.contains("rc=") { break }
                try await Task.sleep(for: .seconds(2))
            }
            Self.say("probe output after the return: \(output.replacingOccurrences(of: "\n", with: " | "))")
            #expect(output.contains("rc=0") && output.contains("result: ok"), "the probe did not finish well: \(output)")
            _ = try? await operations.shell("rm -f \(probeOutput)", limit: .seconds(30))

            let after = try await Self.uiState(operations)
            let answeringAfter = try await Self.renderThreadsAnswer(operations)
            Self.say("after the return: \(after); render threads answer: \(answeringAfter)")
            #expect(answeringAfter.values.allSatisfy { $0 }, "a render thread does not answer after the return: \(answeringAfter)")
            #expect(after.pids == before.pids, "SystemUI or the launcher was replaced: \(before.pids) -> \(after.pids)")
            #expect(after.crashRecords == before.crashRecords && after.crashEvents == before.crashEvents,
                    "new crash or ANR records: \(before.crashRecords) / \(before.crashEvents) -> \(after.crashRecords) / \(after.crashEvents)")
        }
    }

    /// A process that already has a GPU context when the GPU is held and
    /// draws during the hold (the composer's HAL, and an activity of Settings
    /// started again while the screen is off) has a request waiting behind the
    /// closed gate, and the runtime names its process to the application
    /// (`read_gpu_waiters`): the pid and the command name the guest's kernel
    /// gave it, which are the process's own; none is named while the gate is
    /// open or after the release. A process whose context is made during the
    /// hold is not named: its owner is not known until the creation runs. The
    /// activity manager's list says which processes host activities, in the
    /// field the application's policy reads.
    ///
    /// It needs `TEST_RUNNER_ANDARIUM_GPU_HOLD_TESTS=1`.
    @Test(.timeLimit(.minutes(15)))
    func aRequestWaitingBehindTheHeldGPUNamesItsProcessToTheApplication() async throws {
        guard Self.gpuHoldEnabled else { return }
        var runtime: LiveRuntime?
        var offered = false
        defer { Self.restore(runtime, offered: offered) }
        try await withAndroidGuest(cleanupCommand: Self.cleanup, prepare: { model in
            offered = model.mediaPassthroughOffered
            model.mediaPassthroughOffered = true
            model.backgroundModes = .on
            model.guest?.background = .media
            runtime = try #require(model.driver as? LiveRuntime)
            runtime?.makeMediaSource = { DumpMediaSource(shell: AdbGuestShell(operations: $0)) }
        }) { model, operations in
            let runtime = try #require(runtime)
            try await Self.playTone(operations)
            try await Self.requireSound(runtime)
            let open = LiveRuntime.gpuWaitersReading()
            #expect(open?.held == false && open?.waiters.isEmpty == true, "the open gate names waiters: \(String(describing: open))")

            // Settings draws once in front, so that its process has a context.
            let package = "com.android.settings"
            _ = try await operations.shell("am start -W -n \(package)/.Settings; sleep 3", limit: .seconds(60))

            Self.leave()
            try #require(
                await Self.eventually(.seconds(60)) { runtime.pause.phase == .media },
                "the guest was not kept: \(runtime.pause.phase) \(Self.soundState())")
            let held = LiveRuntime.gpuWaitersReading()
            #expect(held?.held == true, "the GPU was not held: \(String(describing: held))")

            // An activity of Settings is started while the screen is off: its
            // first frame is a request the held GPU leaves waiting. The
            // composer's own requests wait too, whatever else does.
            _ = try await operations.shell("am start -n \(package)/.Settings", limit: .seconds(30))
            var named: [GPUWaiter] = []
            let seen = await Self.eventually(.seconds(30)) {
                named = LiveRuntime.gpuWaitersReading()?.waiters ?? []
                return !named.isEmpty
            }
            try #require(seen, "no process waits behind the held GPU: \(String(describing: LiveRuntime.gpuWaitersReading()))")
            try await Task.sleep(for: .seconds(4))
            named = LiveRuntime.gpuWaitersReading()?.waiters ?? named
            Self.say("waiters while held: \(named)")
            // Each is the process of that pid, under the name the kernel gave it.
            for waiter in named {
                #expect(waiter.pid > 1 && !waiter.command.isEmpty)
                let comm = try await operations.shell("cat /proc/\(waiter.pid)/comm", limit: .seconds(30))
                #expect(comm.text.trimmingCharacters(in: .whitespacesAndNewlines) == waiter.command,
                        "pid \(waiter.pid) is \(comm.text), the runtime said \(waiter.command)")
            }
            // What the activity manager says of the processes that host activities
            // (the policy reads its `act:` field).
            let listing = try await operations.shell("dumpsys activity lru | grep -E 'act:'", limit: .seconds(30))
            Self.say("lru lines with an act field: \(listing.text.replacingOccurrences(of: "\n", with: " | "))")
            #expect(AndroidProcessList.parse(listing.text).contains { $0.hostsActivities }, "no process hosts activities: \(listing.text)")
            // The services' records (the policy reads them for a foreground
            // service): the guest's own dump is one the parser knows.
            let services = try await operations.shell(ServiceHosts.command, limit: .seconds(60))
            let records = ServiceHosts.parse(services.text)
            Self.say("service records: \(records?.count ?? 0) processes, exit \(String(describing: services.exitCode))")
            #expect(services.exitCode == 0 && (records?.count ?? 0) > 5, "the services' records are not recognized: \(services.text.prefix(400))")

            Self.returnToForeground()
            try #require(
                await Self.eventually(.seconds(60)) { runtime.pause.phase == .foreground },
                "no foreground: \(runtime.pause.phase)")
            let released = LiveRuntime.gpuWaitersReading()
            #expect(released?.held == false && released?.waiters.isEmpty == true, "the release left waiters: \(String(describing: released))")
            let answered = try await operations.shell("echo back", limit: .seconds(30))
            #expect(answered.text.contains("back"))
        }
    }

    /// On an image that carries the media reader tool, with the application's
    /// own client (nothing is replaced): the host reads the session through
    /// the tool, which gives what `dumpsys` cannot (the duration, so the
    /// scrubber, and seeking), a seek from iOS lands in Android, and the
    /// tool's cost in Android's memory is measured.
    @Test(.timeLimit(.minutes(30)))
    func theMediaReaderToolOfTheImageGivesTheSessionItsPictureAndSeeking() async throws {
        guard Self.bridgeEnabled else { return }
        var runtime: LiveRuntime?
        var offered = false
        // The channel the runtime made for the run, with the application's own client.
        final class Made: @unchecked Sendable { var channel: MediaBridgeChannel? }
        let made = Made()
        defer { Self.restore(runtime, offered: offered) }
        try await withAndroidGuest(cleanupCommand: Self.cleanup, prepare: { model in
            // An unsigned proof image carries the tool but not the manifest's
            // statement of it, so the test says the passthrough is offered, as
            // the other cases do; a release's manifest says it itself.
            offered = model.mediaPassthroughOffered
            model.mediaPassthroughOffered = true
            model.backgroundModes = .on
            model.guest?.background = .media
            runtime = try #require(model.driver as? LiveRuntime)
            runtime?.makeMediaSource = { operations in
                let source = LiveRuntime.productionMediaSource(operations)
                made.channel = source as? MediaBridgeChannel
                return source
            }
        }) { model, operations in
            let runtime = try #require(runtime)
            #expect(runtime.media.active && runtime.media.channel != nil)
            try await Self.playTone(operations)
            try await Self.requireSound(runtime)
            // The tool is started by the first play, and its first NOW reaches the policy.
            let seen = await Self.eventually(.seconds(90)) {
                runtime.pause.mediaState.session?.package == Self.player
                    && runtime.pause.mediaState.session?.source == .bridge
            }
            if !seen { await Self.diagnose(operations) }
            try #require(seen, "no session through the tool: \(String(describing: runtime.pause.mediaState.session))")
            let session = try #require(runtime.pause.mediaState.session)
            print("MEDIA_BRIDGE: session \(session.title) / \(session.artist) duration \(session.durationMs) ms actions \(session.actions.rawValue) artwork \(String(describing: session.artworkID))")
            #expect(session.canSeek && session.durationMs > 0, "the tool gives no duration")
            #expect(session.isPlaying)

            // What the tool costs Android's memory while it runs.
            let memory = try await operations.shell(
                "for p in $(pidof app_process app_process64 2>/dev/null); do "
                    + "if tr '\\0' ' ' < /proc/$p/cmdline | grep -q com.kernarium.media; then "
                    + "echo pid $p; grep -E '^(Rss|Pss|Private_Dirty):' /proc/$p/smaps_rollup; fi; done",
                limit: .seconds(60))
            print("MEDIA_BRIDGE: tool memory in the guest: \(memory.text.replacingOccurrences(of: "\n", with: "; "))")
            #expect(memory.text.contains("Rss"), "no media reader process found: \(memory.text)")

            // A seek from iOS's scrubber lands in Android's session.
            let before = runtime.pause.mediaState.positionSeconds(at: MonotonicClock.continuousSeconds()) ?? 0
            runtime.pause.remoteCommand(.changePlaybackPosition(seconds: before + 40))
            let landed = await Self.eventually(.seconds(30)) {
                let position = runtime.pause.mediaState.positionSeconds(at: MonotonicClock.continuousSeconds()) ?? 0
                return position > before + 30
            }
            print("MEDIA_BRIDGE: seek from \(before) s: now \(String(describing: runtime.pause.mediaState.positionSeconds(at: MonotonicClock.continuousSeconds())))")
            #expect(landed, "the seek did not reach Android's session")

            // Pause from iOS reaches the session and the tool says it paused.
            runtime.pause.remoteCommand(.pause)
            #expect(await Self.eventually(.seconds(60)) { runtime.pause.mediaState.session?.isPlaying != true })

            // A real stream is never closed by the host's limits: every state
            // frame of a minute of play, the seek and the pause reached the
            // decoder, and no frame of the tool broke a bound.
            try await Task.sleep(for: .seconds(30))
            let client = try #require(made.channel).client
            print("MEDIA_BRIDGE: streams started \(client.streamsStarted), violation \(String(describing: client.lastViolationSeen))")
            #expect(client.lastViolationSeen == nil, "the host closed the stream of the tool: \(String(describing: client.lastViolationSeen))")
        }
    }

    // MARK: The guest's tone

    private static let cleanup = "am force-stop \(player); rm -f \(tone)"

    /// A WAV of a tone, `seconds` of it (ten minutes by default), written by
    /// the guest's own shell: 8 kHz mono 16-bit samples whose pattern repeats
    /// every three, which is a tone of 2.7 kHz (the pattern of the line `ab`).
    /// A stay that outlasts the tone ends the media session, and the guest
    /// suspends, so a case lasts less than its tone.
    private static func writeTone(seconds: Int = 600) -> String {
        let dataBytes = seconds * 16_000
        func octal(_ value: Int) -> String {
            (0..<4).map { String(format: "\\%03o", (value >> (8 * $0)) & 0xff) }.joined()
        }
        return "mkdir -p /sdcard/Music; { printf 'RIFF\(octal(dataBytes + 36))WAVEfmt \\020\\000\\000\\000\\001\\000\\001\\000"
            + "\\100\\037\\000\\000\\200\\076\\000\\000\\002\\000\\020\\000data\(octal(dataBytes))'; "
            + "yes ab | head -c \(dataBytes); } > \(tone)"
    }

    /// Writes the tone, has the music player index it and play it, and waits
    /// until Android's media service holds a playing session of the player.
    /// Opening the file from outside (a VIEW intent) plays it in the viewer
    /// with no media session; the session is the one the library's own
    /// "Play random songs" button makes, which the test presses.
    private static func playTone(_ operations: AdbGuestOperations, lasting seconds: Int = 600) async throws {
        // A fresh instance reads `device_provisioned` and `user_setup_complete`
        // as 0, and Android then drops media keys ("user setup is in
        // progress") while the dispatch still exits 0.
        _ = try await operations.shell(completeSetup, limit: .seconds(30))
        var listing = ""
        for _ in 0..<3 where !listing.contains("probe-tone.wav") {
            let prepared = try await operations.shell(
                "\(writeTone(seconds: seconds)); ls -l \(tone); pm grant \(player) android.permission.READ_MEDIA_AUDIO; "
                    + "pm grant \(player) android.permission.POST_NOTIFICATIONS; "
                    + "am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d file://\(tone) >/dev/null 2>&1; sleep 3",
                limit: .seconds(120))
            listing = prepared.text.trimmingCharacters(in: .whitespacesAndNewlines)
        }
        print("MEDIA_BG: tone: \(listing)")
        // The player's first screen takes a moment, and a press that finds the
        // library not yet read does nothing: press again from a fresh start.
        for attempt in 1...3 {
            let pressed = try await operations.shell(pressPlay, limit: .seconds(120))
            print("MEDIA_BG: play \(attempt): \(pressed.text.trimmingCharacters(in: .whitespacesAndNewlines))")
            let deadline = ContinuousClock.now + .seconds(20)
            while ContinuousClock.now < deadline {
                let sessions = try await operations.shell(
                    "dumpsys media_session | grep -c 'state=PLAYING(3)'", limit: .seconds(30))
                if (Int(sessions.text.trimmingCharacters(in: .whitespacesAndNewlines)) ?? 0) > 0 { return }
                try await Task.sleep(for: .seconds(2))
            }
            _ = try await operations.shell("am force-stop \(player)", limit: .seconds(30))
        }
        await diagnose(operations)
        throw TonePlayError()
    }

    private struct TonePlayError: Error, CustomStringConvertible {
        var description: String { "Android has no playing media session of \(MediaBackgroundGuestTests.player)" }
    }

    /// Opens the player and presses the library's "Play random songs", found
    /// through the UI dump, until the button is there.
    private static let pressPlay = #"""
        am start -n org.lineageos.twelve/.MainActivity >/dev/null 2>&1; sleep 5
        for i in 1 2 3 4 5 6; do
          uiautomator dump /sdcard/ui.xml >/dev/null 2>&1
          b=$(tr '>' '\n' < /sdcard/ui.xml | grep playRandomSongsButton | grep -o 'bounds="[^"]*"')
          if [ -n "$b" ]; then
            set -- $(echo "$b" | tr -c '0-9' ' ')
            input tap $((($1+$3)/2)) $((($2+$4)/2))
            echo "pressed $b"
            break
          fi
          sleep 2
        done
        rm -f /sdcard/ui.xml
        """#

    // MARK: Android's UI processes

    private static let uiPackages = ["com.android.systemui", "com.android.launcher3"]

    private static func seconds(since start: ContinuousClock.Instant) -> Int {
        Int((ContinuousClock.now - start).components.seconds)
    }

    /// A line of the case, with the time of day the host's own log lines carry.
    private static func say(_ text: String) {
        let formatter = DateFormatter()
        formatter.dateFormat = "HH:mm:ss.SSS"
        print("[\(formatter.string(from: Date()))] GPU_HOLD: \(text)")
    }

    private struct UIState: CustomStringConvertible {
        var pids: [String: String]
        /// The kernel's state of each render thread (S: asleep, which an idle
        /// one and one that waits for the host both are; the shell cannot read
        /// what a thread waits on).
        var threads: [String]
        /// The system's records of crashes and ANRs, and the event log's.
        var crashRecords: Int
        var crashEvents: Int
        var description: String {
            "pids \(pids.sorted { $0.key < $1.key }.map { "\($0.key)=\($0.value)" }) "
                + "render threads \(threads) crash records \(crashRecords) events \(crashEvents)"
        }
    }

    /// The pids of SystemUI and the launcher, their render threads' kernel
    /// state, and the counts of crash and ANR records in dropbox and in the
    /// event log: the crashes and ANRs of any process, and the deaths of these
    /// two (the trims end cached processes, which is no failure).
    private static let uiStateCommand = #"""
        for pkg in com.android.systemui com.android.launcher3; do
          pids=$(pidof $pkg)
          echo "PID $pkg $pids"
          for p in $pids; do
            for t in /proc/$p/task/*; do
              c=$(cat $t/comm 2>/dev/null)
              case "$c" in
                RenderThread*) echo "RT $pkg $p ${t##*/} $(cut -d' ' -f3 $t/stat 2>/dev/null)";;
              esac
            done
          done
        done
        echo "RECORDS $(dumpsys dropbox 2>/dev/null | grep -c -E '(system_app|data_app|system_server)_(crash|anr)|SYSTEM_(RESTART|TOMBSTONE)')"
        echo "EVENTS $(logcat -b events -d 2>/dev/null | grep -c -E 'am_(anr|crash)|am_proc_died.*(com\.android\.systemui|com\.android\.launcher3)')"
        """#

    private static func uiState(_ operations: AdbGuestOperations) async throws -> UIState {
        let result = try await operations.shell(uiStateCommand, limit: .seconds(60))
        var state = UIState(pids: [:], threads: [], crashRecords: 0, crashEvents: 0)
        for line in result.text.split(separator: "\n") {
            let words = line.split(separator: " ", omittingEmptySubsequences: true).map(String.init)
            switch words.first {
            case "PID" where words.count >= 3:
                state.pids[words[1]] = words.dropFirst(2).joined(separator: ",")
            case "RT" where words.count >= 5:
                state.threads.append("\(words[1]) \(words[2])/\(words[3]) \(words[4])")
            case "RECORDS" where words.count == 2:
                state.crashRecords = Int(words[1]) ?? 0
            case "EVENTS" where words.count == 2:
                state.crashEvents = Int(words[1]) ?? 0
            default:
                break
            }
        }
        return state
    }

    /// Whether each of the two processes' render threads answers. `dumpsys
    /// gfxinfo` has the process's main thread ask its render thread for its
    /// counters and wait; the system gives up on the process after five
    /// seconds and says so. A render thread that waits for the host's fence
    /// answers nothing, and an idle or busy one answers at once.
    private static let renderThreadsCommand = #"""
        for pkg in com.android.systemui com.android.launcher3; do
          out=$(timeout 30 dumpsys gfxinfo $pkg 2>&1)
          case "$out" in
            *"Failure while dumping"*) echo "GFX $pkg stuck";;
            *"Graphics info for pid"*) echo "GFX $pkg ok";;
            *) echo "GFX $pkg other $(echo "$out" | head -c 100 | tr '\n' '_' | tr ' ' '_')";;
          esac
        done
        """#

    /// A package is true when its render thread answered, false when the
    /// system gave up on it. A package that did not show a profile at all is
    /// left out.
    /// The window with focus and the size of a screenshot's PNG: a blank or
    /// black screen compresses to a few kilobytes, a drawn one to many more.
    private struct Screen: CustomStringConvertible {
        var focus: String
        var pngBytes: Int
        /// The window in focus, without the number the window manager gave it.
        var component: String {
            guard let start = focus.range(of: " u0 "), let end = focus.lastIndex(of: "}"), start.upperBound <= end
            else { return "" }
            return String(focus[start.upperBound..<end])
        }
        var description: String { "focus \(focus), screenshot \(pngBytes) bytes" }
    }

    private static func screen(_ operations: AdbGuestOperations) async throws -> Screen {
        let result = try await operations.shell(
            "echo FOCUS $(dumpsys window | grep -m1 -E 'mCurrentFocus=' | tr -s ' '); echo PNG $(screencap -p | wc -c)",
            limit: .seconds(60))
        var screen = Screen(focus: "", pngBytes: 0)
        for line in result.text.split(separator: "\n") {
            if line.hasPrefix("FOCUS") { screen.focus = String(line.dropFirst(6)) }
            if line.hasPrefix("PNG ") { screen.pngBytes = Int(line.dropFirst(4).trimmingCharacters(in: .whitespaces)) ?? 0 }
        }
        return screen
    }

    private static func renderThreadsAnswer(_ operations: AdbGuestOperations) async throws -> [String: Bool] {
        let result = try await operations.shell(renderThreadsCommand, limit: .seconds(90))
        var answers: [String: Bool] = [:]
        for line in result.text.split(separator: "\n") {
            let words = line.split(separator: " ").map(String.init)
            guard words.count >= 3, words[0] == "GFX" else { continue }
            switch words[2] {
            case "ok": answers[words[1]] = true
            case "stuck": answers[words[1]] = false
            default: Self.say("gfxinfo of \(words[1]) says \(words.dropFirst(2).joined(separator: " "))")
            }
        }
        return answers
    }

    // MARK: Helpers

    /// What Android says about the player and its sound when the host saw none.
    private static func diagnose(_ operations: AdbGuestOperations) async {
        let command = "dumpsys media_session | head -70; echo ---; dumpsys media.audio_flinger | grep -i -E 'standby|Output thread|Tracks|active' | head -20; "
            + "echo ---; pidof \(player); uiautomator dump /sdcard/ui.xml >/dev/null 2>&1; tr '>' '\\n' < /sdcard/ui.xml | grep -o -E 'text=\"[^\"]+\"' | head -20; "
            + "logcat -d -t 400 | grep -i -E 'twelve|media3|AudioTrack|exoplayer' | tail -30"
        if let output = try? await operations.shell(command, limit: .seconds(60)) {
            print("MEDIA_BG diagnostics: \(output.text)")
        }
    }

    /// The edges UIKit posts when the person leaves.
    private static func leave() {
        let center = NotificationCenter.default
        center.post(name: UIApplication.willResignActiveNotification, object: UIApplication.shared)
        center.post(name: UIApplication.didEnterBackgroundNotification, object: UIApplication.shared)
    }

    private static func returnToForeground() {
        let center = NotificationCenter.default
        center.post(name: UIApplication.willEnterForegroundNotification, object: UIApplication.shared)
        center.post(name: UIApplication.didBecomeActiveNotification, object: UIApplication.shared)
    }

    /// Puts the model back as a release has it, for the next test. A test that
    /// failed behind the screen leaves the app there, and the next boot would
    /// wait at the launch hold for a return nobody sends, so the return goes
    /// out here too (it does nothing in the foreground).
    private static func restore(_ runtime: LiveRuntime?, offered: Bool) {
        runtime?.model?.mediaPassthroughOffered = offered
        runtime?.model?.backgroundModes = BackgroundModesLaunch.availability(in: ProcessInfo.processInfo.environment)
        runtime?.makeMediaSource = LiveRuntime.productionMediaSource
        returnToForeground()
    }

    /// The host's output has the guest's sound running: what the edge decides
    /// by. The Simulator's output device goes away while the Mac's display
    /// sleeps and is made again about every two minutes, so a run that finds no
    /// sound says what the display was doing.
    private static func requireSound(_ runtime: LiveRuntime) async throws {
        let heard = await eventually(.seconds(60)) {
            let state = AudioActivityBridge.runtimeState()
            return state?.stream == Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED)
                && state?.silence == Int32(KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND)
        }
        print("MEDIA_BG: output \(soundState()), the policy's \(runtime.pause.mediaState.output)")
        try #require(heard, "no sound reached the output \(soundState())")
    }

    private static func soundState() -> String {
        guard let state = AudioActivityBridge.runtimeState() else { return "(output state unreadable)" }
        return "(output stream \(state.stream), silence \(state.silence))"
    }

    private static func eventually(_ limit: Duration, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + limit
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(200))
        }
        return condition()
    }

    /// The CPU time the guest's vCPU threads used over `interval`.
    private static func cpuAdvance(_ driver: any RuntimeDriver, over interval: Duration) async throws -> UInt64 {
        let first = try #require(await driver.readStatistics())
        try await Task.sleep(for: interval)
        let second = try #require(await driver.readStatistics())
        try #require(first.bootIndex == second.bootIndex)
        return second.processorTimeNanoseconds &- first.processorTimeNanoseconds
    }

    /// The guest's CPU time stands still and nothing answers adb.
    private static func expectStopped(_ driver: any RuntimeDriver) async throws {
        var settled = false
        let deadline = ContinuousClock.now + .seconds(60)
        while ContinuousClock.now < deadline {
            if try await cpuAdvance(driver, over: .seconds(2)) == 0 {
                settled = true
                break
            }
        }
        try #require(settled, "the guest's CPU time still runs")
        let held = try await cpuAdvance(driver, over: .seconds(5))
        #expect(held == 0, "the guest's CPU time ran \(held) ns while held")
    }
}
