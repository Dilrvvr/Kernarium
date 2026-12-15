// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import Testing
@testable import Kernarium

/// What the background policy asks for at each lifecycle edge, in order. The
/// order is the point: the host GPU is held before the guest can reach it
/// while it is revoked, and released only once the guest is paused or kept
/// alive.
@MainActor
struct BackgroundControllerTests {
    /// Waits, for at most two seconds, for something that reaches the main
    /// actor after the test yields to it.
    private func settle(_ condition: () -> Bool) async {
        let deadline = DispatchTime.now() + .seconds(2)
        while !condition() && DispatchTime.now() < deadline {
            try? await Task.sleep(for: .milliseconds(5))
        }
    }

    private final class Deadline: BackgroundCancellable {
        let action: @MainActor () -> Void
        var cancelled = false

        init(_ action: @escaping @MainActor () -> Void) {
            self.action = action
        }

        func cancel() { cancelled = true }
    }

    private final class Grace: BackgroundCancellable {
        let name: String
        weak var effects: Effects?

        init(_ name: String, _ effects: Effects) {
            self.name = name
            self.effects = effects
        }

        func cancel() { effects?.log.add("end \(name)") }
    }

    /// Records every request and lets a test fire the policy's timers.
    private final class Effects: BackgroundEffects {
        let log = CallLog()
        var calls: [String] {
            get { log.entries }
            set { log.entries = newValue }
        }
        let gpuHold: GuestGPUHold
        var pictureInPictureCanStart = false
        var pictureInPictureActive = false
        var deadlines: [Deadline] = []

        init() {
            gpuHold = GuestGPUHold(gate: RecordingGate(log))
        }

        func flushGuest(until deadline: DispatchTime?) {
            log.add("flush")
        }
        func quiesceGuest(reason: String, until deadline: DispatchTime?) {
            log.add("quiesce \(reason)")
        }
        func resumeGuest() { log.add("resume") }
        func setPageCacheTrimming(_ enabled: Bool) {
            log.add("trim \(enabled ? "on" : "off")")
        }
        func setBackgroundThrottle(_ enabled: Bool) {
            log.add("throttle \(enabled ? "on" : "off")")
        }
        func stopPictureInPicture() { log.add("stop pip") }
        func keepScheduled(named name: String) -> any BackgroundCancellable {
            log.add("begin \(name)")
            return Grace(name, self)
        }
        func schedule(
            after seconds: TimeInterval,
            _ action: @escaping @MainActor () -> Void
        ) -> any BackgroundCancellable {
            let deadline = Deadline(action)
            deadlines.append(deadline)
            return deadline
        }

        func expire() {
            for deadline in deadlines where !deadline.cancelled {
                deadline.action()
            }
        }
    }

    /// What reached the runtime's page-cache trimming switch, from any thread.
    private nonisolated final class TrimmingSwitch: @unchecked Sendable {
        private let lock = NSLock()
        private var settings: [Int32] = []
        private var onMainThread = false

        func set(_ enabled: Int32) -> Int32 {
            lock.withLock {
                settings.append(enabled)
                onMainThread = onMainThread || Thread.isMainThread
            }
            return 0
        }

        var received: [Int32] { lock.withLock { settings } }
        var reachedOnMainThread: Bool { lock.withLock { onMainThread } }
    }

    private func controller(
        _ mode: BackgroundMode,
        _ effects: Effects
    ) -> BackgroundController {
        BackgroundController(effects: effects, mode: { mode })
    }

    @Test
    func aGuestThatChoseNothingIsHeldThenQuiescedAndResumedOnReturn() {
        let effects = Effects()
        let policy = controller(.off, effects)

        policy.didEnterBackground()
        #expect(effects.calls == ["hold", "quiesce background"])
        #expect(policy.phase == .quiesced)

        policy.willEnterForeground()
        #expect(
            effects.calls == [
                "hold", "quiesce background", "release", "resume",
            ])
        #expect(policy.phase == .foreground)
    }

    @Test
    func aWindowThatStartsKeepsTheGuestRunningAndReleasesTheGPU() {
        let effects = Effects()
        effects.pictureInPictureCanStart = true
        let policy = controller(.pictureInPicture, effects)

        policy.didEnterBackground()
        #expect(
            effects.calls == [
                "hold", "flush", "begin picture-in-picture",
            ])
        #expect(policy.phase == .awaitingPictureInPicture)

        policy.pictureInPictureDidStart()
        #expect(
            Array(effects.calls.dropFirst(3)) == [
                "end picture-in-picture", "release", "trim on", "throttle on",
            ])
        #expect(policy.phase == .keptRunning)
        #expect(!effects.calls.contains { $0.hasPrefix("quiesce") })

        policy.willEnterForeground()
        #expect(effects.calls.suffix(2) == ["throttle off", "trim off"])
        #expect(!effects.calls.contains("resume"))
        #expect(policy.phase == .foreground)
    }

    /// A restarted guest boots a new kernel with neither the page-cache
    /// trimming nor the throttled vCPUs the policy gave the old one, so a
    /// guest kept running in a window gets both again, and nothing else.
    @Test
    func aGuestKeptRunningInAWindowThatRestartsGetsItsEdgesAgain() {
        let effects = Effects()
        effects.pictureInPictureCanStart = true
        let policy = controller(.pictureInPicture, effects)
        policy.didEnterBackground()
        policy.pictureInPictureDidStart()
        effects.calls.removeAll()

        policy.guestDidRestart()
        #expect(effects.calls == ["trim on", "throttle on"])
        #expect(policy.phase == .keptRunning)

        // The guest still leaves the background the way it entered it.
        policy.willEnterForeground()
        #expect(effects.calls.suffix(2) == ["throttle off", "trim off"])
        #expect(!effects.calls.contains("resume"))
    }

    /// A guest in the foreground, or one the policy paused, wants neither
    /// edge: asking would trim the cache of a guest the user is using, or
    /// throttle one that is paused.
    @Test
    func aRestartAsksNothingOfAGuestThatIsInTheForegroundOrPaused() {
        let foreground = Effects()
        let inForeground = controller(.pictureInPicture, foreground)
        inForeground.guestDidRestart()
        #expect(foreground.calls.isEmpty)

        let paused = Effects()
        let policy = controller(.off, paused)
        policy.didEnterBackground()
        paused.calls.removeAll()
        policy.guestDidRestart()
        #expect(paused.calls.isEmpty)
        #expect(policy.phase == .quiesced)

        let waiting = Effects()
        waiting.pictureInPictureCanStart = true
        let waitingPolicy = controller(.pictureInPicture, waiting)
        waitingPolicy.didEnterBackground()
        waiting.calls.removeAll()
        waitingPolicy.guestDidRestart()
        #expect(waiting.calls.isEmpty)
        #expect(waitingPolicy.phase == .awaitingPictureInPicture)
    }

    /// The application's effects pass the policy's trimming edges to the
    /// runtime, in order and away from the main thread, since the switch may
    /// wait for the guest's console.
    @Test
    func theTrimmingEdgesReachTheRuntimeOffTheMainThread() async throws {
        let runtime = TrimmingSwitch()
        let effects = SystemBackgroundEffects(
            persistence: .shared,
            pictureInPicture: nil,
            pageCacheTrimming: { runtime.set($0) }
        )

        effects.setPageCacheTrimming(true)
        effects.setPageCacheTrimming(false)
        #expect(try await eventually { runtime.received.count == 2 })
        #expect(runtime.received == [1, 0])
        #expect(!runtime.reachedOnMainThread)
    }

    @Test
    func aWindowThatDoesNotStartInTimePausesTheGuest() {
        let effects = Effects()
        effects.pictureInPictureCanStart = true
        let policy = controller(.pictureInPicture, effects)
        policy.didEnterBackground()

        effects.expire()
        #expect(
            Array(effects.calls.dropFirst(3)) == [
                "end picture-in-picture",
                "quiesce picture in picture did not start",
            ])
        #expect(policy.phase == .quiesced)
        // The GPU stayed held from the edge: nothing released it.
        #expect(!effects.calls.contains("release"))

        policy.willEnterForeground()
        #expect(effects.calls.suffix(2) == ["release", "resume"])
    }

    @Test
    func aWindowThatFailsToStartPausesTheGuest() {
        let effects = Effects()
        effects.pictureInPictureCanStart = true
        let policy = controller(.pictureInPicture, effects)
        policy.didEnterBackground()

        policy.pictureInPictureDidFailToStart()
        #expect(policy.phase == .quiesced)
        #expect(
            effects.calls.contains(
                "quiesce picture in picture did not start"
            ))
        // The start deadline is withdrawn: it cannot pause the guest twice.
        effects.expire()
        #expect(effects.calls.filter { $0.hasPrefix("quiesce") }.count == 1)
    }

    @Test
    func closingTheWindowInTheBackgroundHoldsTheGPUAndPausesTheGuest() {
        let effects = Effects()
        effects.pictureInPictureCanStart = true
        let policy = controller(.pictureInPicture, effects)
        policy.didEnterBackground()
        policy.pictureInPictureDidStart()
        effects.calls.removeAll()

        policy.pictureInPictureDidStop()
        #expect(
            effects.calls == [
                "throttle off", "trim off", "hold",
                "quiesce picture in picture closed",
            ])
        #expect(policy.phase == .quiesced)

        policy.willEnterForeground()
        #expect(effects.calls.suffix(2) == ["release", "resume"])
    }

    @Test
    func closingTheWindowInTheForegroundChangesNothing() {
        let effects = Effects()
        effects.pictureInPictureCanStart = true
        let policy = controller(.pictureInPicture, effects)
        policy.didEnterBackground()
        policy.pictureInPictureDidStart()
        policy.willEnterForeground()
        effects.calls.removeAll()

        policy.pictureInPictureDidStop()
        #expect(effects.calls.isEmpty)
        #expect(policy.phase == .foreground)
    }

    @Test
    func aWindowThatIsAlreadyUpAtTheEdgeNeedsNoWait() {
        let effects = Effects()
        effects.pictureInPictureCanStart = true
        effects.pictureInPictureActive = true
        let policy = controller(.pictureInPicture, effects)

        policy.didEnterBackground()
        #expect(
            effects.calls == [
                "hold", "flush", "release", "trim on", "throttle on",
            ])
        #expect(policy.phase == .keptRunning)
    }

    @Test
    func aGuestWhoseWindowCannotStartPausesLikeAnyOther() {
        let effects = Effects()
        effects.pictureInPictureCanStart = false
        let policy = controller(.pictureInPicture, effects)

        policy.didEnterBackground()
        #expect(effects.calls == ["hold", "quiesce background"])
        #expect(policy.phase == .quiesced)
    }

    @Test
    func returningWhileTheWindowIsStillAwaitedCancelsTheWait() {
        let effects = Effects()
        effects.pictureInPictureCanStart = true
        let policy = controller(.pictureInPicture, effects)
        policy.didEnterBackground()

        policy.willEnterForeground()
        #expect(effects.calls.suffix(2) == ["end picture-in-picture", "release"])
        #expect(!effects.calls.contains("resume"))
        effects.expire()
        #expect(
            !effects.calls.contains {
                $0.hasPrefix("quiesce")
            })
        #expect(policy.phase == .foreground)
    }

    @Test
    func becomingActiveClosesAWindowThatIsStillUp() {
        let effects = Effects()
        let policy = controller(.pictureInPicture, effects)
        policy.didBecomeActive()
        #expect(effects.calls.isEmpty)

        effects.pictureInPictureActive = true
        policy.didBecomeActive()
        #expect(effects.calls == ["stop pip"])
    }

    @Test
    func aSecondEdgeWhileInTheBackgroundIsIgnored() {
        let effects = Effects()
        let policy = controller(.off, effects)
        policy.didEnterBackground()
        effects.calls.removeAll()
        policy.didEnterBackground()
        #expect(effects.calls.isEmpty)
    }

    // MARK: Space pause

    /// A guest paused for space is resident and suspended: an edge that wrote
    /// its storage back, quiesced it or resumed it would end the suspension,
    /// and a quiesce would write the RAM image the device has no room for.
    @Test
    func anEdgeLeavesAGuestPausedForSpaceAloneAndHoldsTheGPU() {
        let effects = Effects()
        let policy = controller(.off, effects)
        policy.spacePauseBegan()
        #expect(policy.spaceHeld)
        #expect(!policy.guestRuns)

        policy.didEnterBackground()
        #expect(effects.calls == ["hold"])
        #expect(policy.phase == .quiesced)

        // The return releases the GPU and wakes nothing.
        policy.willEnterForeground()
        #expect(effects.calls == ["hold", "release"])
        #expect(policy.phase == .foreground)
        #expect(policy.spaceHeld)
    }

    @Test
    func everyModeLeavesAGuestPausedForSpaceAlone() {
        for mode in BackgroundMode.allCases {
            let effects = Effects()
            effects.pictureInPictureCanStart = true
            let policy = controller(mode, effects)
            policy.spacePauseBegan()
            policy.didEnterBackground()
            #expect(effects.calls == ["hold"], "\(mode)")
            #expect(policy.phase == .quiesced, "\(mode)")
            #expect(effects.deadlines.isEmpty, "\(mode)")
        }
    }

    /// The pause begins while the policy keeps the guest running unseen: what
    /// ran it ends first, so the suspension is not throttled, and the GPU of a
    /// window that closes is held.
    @Test
    func aPauseForSpaceEndsWhatKeepsTheGuestRunningUnseen() {
        let window = Effects()
        window.pictureInPictureCanStart = true
        window.pictureInPictureActive = true
        let windowPolicy = controller(.pictureInPicture, window)
        windowPolicy.didEnterBackground()
        windowPolicy.pictureInPictureDidStart()
        #expect(windowPolicy.phase == .keptRunning)
        window.calls.removeAll()

        windowPolicy.spacePauseBegan()
        #expect(
            window.calls == [
                "throttle off", "trim off", "hold", "stop pip",
            ])
        #expect(windowPolicy.phase == .quiesced)
        // Closing the window afterwards asks nothing more of the guest.
        windowPolicy.pictureInPictureDidStop()
        #expect(!window.calls.contains { $0.hasPrefix("quiesce") })

        let waiting = Effects()
        waiting.pictureInPictureCanStart = true
        let waitingPolicy = controller(.pictureInPicture, waiting)
        waitingPolicy.didEnterBackground()
        #expect(waitingPolicy.phase == .awaitingPictureInPicture)
        waiting.calls.removeAll()

        waitingPolicy.spacePauseBegan()
        #expect(waiting.calls == ["end picture-in-picture"])
        #expect(waitingPolicy.phase == .quiesced)
        // The window the system starts later does not run the guest again.
        waitingPolicy.pictureInPictureDidStart()
        #expect(waitingPolicy.phase == .quiesced)
        #expect(!waiting.calls.contains("release"))
    }

    /// The window that the system starts as the app left is not wanted for a
    /// guest the pause ended before it opened, and no deadline wakes it.
    @Test
    func theWindowDeadlineOfAGuestPausedForSpaceDoesNothing() {
        let effects = Effects()
        effects.pictureInPictureCanStart = true
        let policy = controller(.pictureInPicture, effects)
        policy.didEnterBackground()
        policy.spacePauseBegan()
        effects.calls.removeAll()

        effects.expire()
        #expect(effects.calls.isEmpty)
        #expect(policy.phase == .quiesced)
    }

    @Test
    func aPauseThatEndsInTheForegroundAsksNothingOfTheGuest() {
        let effects = Effects()
        let policy = controller(.off, effects)
        policy.spacePauseBegan()
        policy.spacePauseEnded(guestSuspended: true)
        #expect(!policy.spaceHeld)
        #expect(policy.guestRuns)
        #expect(effects.calls.isEmpty)

        // The edges are the policy's again.
        policy.didEnterBackground()
        #expect(effects.calls == ["hold", "quiesce background"])
        policy.willEnterForeground()
        #expect(effects.calls.suffix(2) == ["release", "resume"])
    }

    /// A guest that could not be suspended runs on. Behind an application that
    /// left the foreground it is paused as the background asks, which is what
    /// the edge would have done.
    @Test
    func aGuestThatCouldNotBePausedIsQuiescedByTheBackgroundAfterwards() {
        let effects = Effects()
        let policy = controller(.off, effects)
        policy.spacePauseBegan()
        policy.didEnterBackground()
        effects.calls.removeAll()

        policy.spacePauseEnded(guestSuspended: false)
        #expect(effects.calls == ["quiesce background"])
        #expect(policy.phase == .quiesced)
        #expect(!policy.spaceHeld)

        policy.willEnterForeground()
        #expect(effects.calls.suffix(2) == ["release", "resume"])
    }

    @Test
    func aGuestThatCouldNotBePausedInTheForegroundKeepsRunning() {
        let effects = Effects()
        let policy = controller(.off, effects)
        policy.spacePauseBegan()
        policy.spacePauseEnded(guestSuspended: false)
        #expect(effects.calls.isEmpty)
        #expect(policy.guestRuns)
        #expect(policy.isForeground)
    }

    @Test
    func theSpacePauseCallsAreIdempotent() {
        let effects = Effects()
        effects.pictureInPictureCanStart = true
        let policy = controller(.pictureInPicture, effects)
        policy.spacePauseEnded(guestSuspended: true)
        #expect(effects.calls.isEmpty)

        policy.didEnterBackground()
        policy.spacePauseBegan()
        effects.calls.removeAll()
        policy.spacePauseBegan()
        #expect(effects.calls.isEmpty)
        #expect(policy.phase == .quiesced)
    }

    @Test
    func eachGuestKeepsItsOwnModeAndDefaultsToPausing() throws {
        let suite = "background-settings-\(UUID().uuidString)"
        let defaults = try #require(UserDefaults(suiteName: suite))
        defer { defaults.removePersistentDomain(forName: suite) }
        let settings = BackgroundSettings(defaults: defaults)

        #expect(settings.mode(forGuest: "kde.erofs") == .off)
        settings.setMode(.pictureInPicture, forGuest: "kde.erofs")
        #expect(settings.mode(forGuest: "kde.erofs") == .pictureInPicture)
        #expect(settings.mode(forGuest: "android.kern") == .off)

        settings.setMode(.off, forGuest: "kde.erofs")
        #expect(settings.mode(forGuest: "kde.erofs") == .off)
        #expect(
            defaults.dictionaryRepresentation().keys.allSatisfy {
                !$0.hasPrefix(BackgroundSettings.keyPrefix)
            })

        // Automation can force a mode for one launch without touching what
        // the user chose; a mode this build does not know is ignored.
        let forced = BackgroundSettings(
            defaults: defaults,
            environment: [BackgroundSettings.environmentKey: "pictureInPicture"]
        )
        #expect(forced.mode(forGuest: "android.kern") == .pictureInPicture)
        let unknown = BackgroundSettings(
            defaults: defaults,
            environment: [BackgroundSettings.environmentKey: "someday"]
        )
        #expect(unknown.mode(forGuest: "android.kern") == .off)

        // A kept guest is throttled unless automation turns that off.
        #expect(settings.throttlesKeptGuest)
        #expect(
            !BackgroundSettings(
                defaults: defaults,
                environment: [BackgroundSettings.throttleEnvironmentKey: "0"]
            ).throttlesKeptGuest)

        // A value this build does not know pauses, whatever it once meant:
        // the choice of a time-limited stay is one such value, stored or
        // forced for a launch.
        defaults.set("someday", forKey: BackgroundSettings.keyPrefix + "x")
        #expect(settings.mode(forGuest: "x") == .off)
        defaults.set("keepRunning", forKey: BackgroundSettings.keyPrefix + "kept")
        #expect(settings.mode(forGuest: "kept") == .off)
        let forcedKeep = BackgroundSettings(
            defaults: defaults,
            environment: [BackgroundSettings.environmentKey: "keepRunning"]
        )
        #expect(forcedKeep.mode(forGuest: "kept") == .off)
        #expect(BackgroundMode(rawValue: "keepRunning") == nil)
    }
}
