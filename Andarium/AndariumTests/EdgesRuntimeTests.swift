// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// What Andarium tells Android of the screen (`EdgesRuntime`) and what the layout then does with the
/// answer (`AppModel.guestArea`), against a stand-in for the guest's shell that answers as the helper in the
/// image does. The rules of the exchange are `EdgesLink`'s and the search's; these are the wiring: when an
/// exchange is sent, what the model shows at each point, and the moments that end or restart one.
@MainActor
@Suite(.serialized)
struct EdgesRuntimeTests {
    /// A gate that a test opens, which stays open. The waiter resumes on the main actor, in the turn that opens the
    /// gate, so that what else the turn queues comes after it.
    @MainActor final class Gate {
        private var isOpen = false
        private var waiters: [CheckedContinuation<Void, Never>] = []
        func wait() async {
            guard !isOpen else { return }
            await withCheckedContinuation { waiters.append($0) }
        }
        func open() {
            isOpen = true
            let resumed = waiters
            waiters = []
            for waiter in resumed { waiter.resume() }
        }
    }

    /// The guest's shell: every request it was sent is kept, and what it answers is the test's to say.
    @MainActor
    final class FakeShell {
        enum Behaviour {
            /// Answers as the helper does.
            case helper
            /// Answers that the shape was never written.
            case notWritten
            /// The adb shell cannot be reached.
            case unreachable
            /// Answers as the helper does, once the gate is open.
            case parked(Gate)
            /// Refuses the shape as out of range once the gate is open, as the helper does for a display that
            /// changed under its verification, and answers as the helper does for every request after it.
            case parkedRefusal(Gate)
            /// The adb shell is gone once the gate is open, as it is when Android powers off while a request waits.
            case parkedUnreachable(Gate)
        }
        var behaviour = Behaviour.helper
        private(set) var commands: [String] = []
        private(set) var requests: [EdgesRequest] = []
        /// The requests that were answered, whether or not anything still waits for the answer.
        private(set) var answered = 0

        func shell(_ command: String, _ limit: Duration) async throws -> ShellResult {
            commands.append(command)
            guard let range = command.range(of: "\(EdgesProtocol.requestKey) '"),
                  let end = command[range.upperBound...].firstIndex(of: "'"),
                  case .request(let request) = EdgesRequest.parse(String(command[range.upperBound..<end]))
            else { throw CancellationError() }
            requests.append(request)
            switch behaviour {
            case .unreachable:
                throw CancellationError()
            case .notWritten:
                answered += 1
                return ShellResult(stdout: Data("nostart idle\n".utf8), exitCode: 3)
            case .parked(let gate):
                await gate.wait()
            case .parkedUnreachable(let gate):
                await gate.wait()
                answered += 1
                throw CancellationError()
            case .parkedRefusal(let gate):
                behaviour = .helper
                await gate.wait()
                answered += 1
                let line = EdgesAnswer(
                    subject: .request(request.id), generation: request.generation,
                    digest: .value(request.payload.digest), state: .refused(.range)).line
                return ShellResult(stdout: Data((line + "\n").utf8), exitCode: 0)
            case .helper:
                break
            }
            answered += 1
            let digest: EdgesAnswer.Digest = request.payload == .off ? .off : .value(request.payload.digest)
            let line = EdgesAnswer(
                subject: .request(request.id), generation: request.generation, digest: digest,
                state: request.payload == .off ? .off : .applied).line
            return ShellResult(stdout: Data((line + "\n").utf8), exitCode: 0)
        }
    }

    // MARK: Fixtures

    private func model(
        displayEdges: Int = 1, screen: ScreenReading?, area: ScreenArea = .whole, factor: Double = 2, native: Double = 1
    ) -> AppModel {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r30", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                displayEdges: displayEdges, appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.screenNativeScale = native
        model.launchScale = .factor(factor)
        model.screenArea = area
        model.screen = screen
        model.fold = screen?.fold
        model.phase = .running(.normal)
        return model
    }

    private func runtime(for model: AppModel, guest: FakeShell, settle: Duration = .milliseconds(1)) -> EdgesRuntime {
        let runtime = EdgesRuntime(model: model) { command, limit in try await guest.shell(command, limit) }
        runtime.settleDelay = settle
        runtime.log = { _ in }
        return runtime
    }

    /// Waits for `condition`, which the runtime's tasks bring about on the main actor.
    private func until(_ condition: @MainActor () -> Bool, for limit: Duration = .seconds(10)) async -> Bool {
        let deadline = ContinuousClock.now + limit
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(10))
        }
        return condition()
    }

    /// Lets everything the runtime has pending run: nothing is sent or answered for a moment.
    private func settled(_ model: AppModel, _ guest: FakeShell) async {
        var seen = -1
        for _ in 0..<100 {
            try? await Task.sleep(for: .milliseconds(60))
            let now = guest.commands.count * 1000 + guest.answered
            if now == seen && model.edgesLink.sending == nil { return }
            seen = now
        }
    }

    /// The iPad's window with corners of another size: another shape for the scene to need.
    private func pad(corners: CGFloat) -> ScreenReading {
        var reading = ScreenFixtures.pad()
        reading.corners = .uniform(corners)
        return reading
    }

    // MARK: Boot, answer, area

    @Test func theAnswerOfTheFirstExchangeGrowsTheGuestAndNothingIsSentAgain() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        let need = try #require(model.edgesNeed)
        runtime.begin()
        #expect(model.guestArea == nil, "the guest starts in the safe area")
        #expect(guest.commands.isEmpty, "nothing is asked before Android is up")
        runtime.androidIsUp()
        #expect(await until { model.guestArea != nil })
        let request = try #require(guest.requests.first)
        #expect(request.mode == .apply && request.payload == need.payload)
        #expect(model.guestArea == CGRect(x: 0, y: 0, width: 402, height: 874))
        #expect(model.edgesLink.outcome == .told && !model.edgesNoticeShowing)
        await settled(model, guest)
        #expect(guest.requests.count == 1, "the guest's growth asks for nothing more")
    }

    @Test func theStatisticsHangBelowTheIslandOnlyOnceAndroidHasAnsweredAndOnlyUnderTheWholeScreen() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        #expect(model.hudLift == 0, "the capsule keeps its place until the guest has the whole screen")
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.guestArea != nil })
        // The island of an iPhone 18 Pro ends 50.67 points down: the capsule's top is 8 below it, the safe area's
        // top edge 62 and the capsule's ordinary margin 24 above that.
        #expect(abs(model.hudLift - (62 + 24 - (152.0 / 3 + 8))) < 0.001)
        #expect(StatsPlacement.capsuleTop(lift: model.hudLift) < 0, "above the safe area's top edge, below the island")
        #expect(StatsPlacement.noticeTop(statsShowing: true, lift: model.hudLift) > 0)
        // Not in Recovery: the bottom edge is not deferred there, so the guest does not have the whole screen.
        model.sessionDefersBottomEdge = false
        #expect(model.hudLift == 0)
        model.sessionDefersBottomEdge = true
        #expect(await until { model.hudLift > 0 }, "the capsule hangs below the island again once Android holds the shape")
        // Nor under another option, nor in a window of the screen.
        model.screenArea = .bottom
        #expect(model.hudLift == 0)
        model.screenArea = .whole
        #expect(await until { model.hudLift > 0 })
        var window = ScreenFixtures.island()
        window.fillsScreen = false
        model.screen = window
        #expect(model.hudLift == 0)
        model.screen = ScreenFixtures.island()
        #expect(await until { model.hudLift > 0 })
    }

    /// The housing is at the glass's top, which is the person's top only while Android is upright: turned, the views
    /// hang from another edge and have nothing to clear.
    @Test func theStatisticsClearTheHousingOnlyWhileAndroidIsUpright() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.hudLift > 0 })
        #expect(model.hudLift(turn: .upright) == model.hudLift)
        for turn in [AndroidTurn.left, .upsideDown, .right] {
            #expect(
                model.hudLift(turn: turn) == 0, "\(turn): the capsule hangs clear of a housing that is not at its top")
        }
    }

    @Test func onTheCoverBesideItsStripTheStatisticsKeepTheirMarginAndTheModelLiftsNothing() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.cover())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told && model.guestAreaKind == .whole })
        #expect(model.hudLift == 0, "the plan's frame already holds the capsule")
        let plan = try #require(model.sessionPlan)
        #expect(plan.hud == plan.controls, "the camera is in the strip beside the safe area")
    }

    /// The plan's frame is the one that hangs the capsule below the camera, and the model adds nothing to it: a lift
    /// as well would put the capsule and the notices below the camera twice.
    @Test func aCameraOverTheCoversSafeAreaHasThePlanHangTheStatisticsBelowItAndTheModelLiftNothing() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.coverUnderItsCamera())
        let runtime = runtime(for: model, guest: guest)
        #expect(model.hudLift == 0 && model.sessionPlan?.hud == model.sessionPlan?.controls, "before Android answers")
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told && model.guestAreaKind == .whole })
        let plan = try #require(model.sessionPlan)
        #expect(plan.guest == CGRect(x: 0, y: 0, width: 466, height: 678), "the guest has the whole cover")
        #expect(plan.hud.minY > plan.controls.minY, "the hanging frame is the plan's: below the camera")
        // The camera Android is told is the reported one grown by a point: it ends at 29.33 + 37 + 1.
        #expect(abs(plan.hud.minY + HudPlacement.capsuleTop - (29.33 + 37 + 1 + HudPlacement.housingGap)) < 0.001)
        #expect(plan.hud.maxY == plan.controls.maxY)
        #expect(model.hudLift == 0, "and the model's lift is not added to it")
        #expect(StatsPlacement.capsuleTop(lift: model.hudLift) == StatsPlacement.top)
        #expect(StatsPlacement.noticeTop(statsShowing: true, lift: model.hudLift) == StatsPlacement.noticeTop(statsShowing: true))
    }

    @Test func extendToBottomTakesTheBottomOnlyOnceTheFirstExchangeHasEnded() async throws {
        let guest = FakeShell()
        let gate = Gate()
        guest.behaviour = .parked(gate)
        let model = model(screen: ScreenFixtures.island(), area: .bottom)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        #expect(model.guestArea == nil, "the safe area until Android has answered")
        gate.open()
        #expect(await until { model.guestArea != nil })
        #expect(model.guestAreaKind == .bottom)
    }

    @Test func theSafeAreaOptionStatesNoShapeAndKeepsTheSafeArea() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island(), area: .safeArea)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        #expect(guest.requests.count == 1 && guest.requests.first?.payload == .off, "an earlier run's shape is taken off")
        #expect(model.guestArea == nil && !model.edgesNoticeShowing)
    }

    // MARK: A boot that was told the shape

    @Test func aBootThatWasToldHasItsAreaFromTheFirstFrameAndTheFirstExchangeIsItsCheck() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        var lines: [String] = []
        runtime.log = { lines.append($0) }
        let need = try #require(model.edgesNeed)
        runtime.begin(told: need.payload)
        #expect(model.edgesLink.outcome == .boot && model.edgesLink.held == need.payload)
        #expect(model.guestArea == CGRect(x: 0, y: 0, width: 402, height: 874), "the whole screen from the first frame")
        #expect(guest.commands.isEmpty, "nothing is asked before Android is up")
        #expect(lines.count == 1 && lines[0].hasPrefix("Android is told the screen's shape at boot"), "\(lines)")
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let request = try #require(guest.requests.first)
        #expect(request.mode == .apply && request.payload == need.payload, "the check states the shape")
        #expect(model.guestArea == CGRect(x: 0, y: 0, width: 402, height: 874) && !model.edgesNoticeShowing)
        await settled(model, guest)
        #expect(guest.requests.count == 1)
        runtime.end()
    }

    @Test func aReadingThatComesDuringTheKernelsStartIsStatedByTheExchangeAfterBoot() async throws {
        // A start that was not told (the wait for the reading ran out): the scene is read while the kernel starts.
        let guest = FakeShell()
        let model = model(screen: nil, area: .whole)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        #expect(model.edgesLink.outcome == .none && model.edgesNeed == nil)
        model.fold = ScreenFixtures.island().fold
        model.screen = ScreenFixtures.island()
        await settled(model, guest)
        #expect(guest.commands.isEmpty, "nothing is asked before Android is up")
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        #expect(guest.requests.first?.payload == model.edgesNeed?.payload && guest.requests.count == 1)
        #expect(model.guestAreaKind == .whole && !model.edgesNoticeShowing)
        runtime.end()
    }

    @Test func aBootThatWasToldTheSafeAreaOptionTakesNothingBeyondIt() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island(), area: .safeArea)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin(told: EdgesPayload.off)
        #expect(model.edgesLink.outcome == .none && model.guestArea == nil, "a start that tells nothing is no told boot")
        runtime.end()
    }

    @Test func aChangeOfTheSceneBeforeAndroidIsUpForgetsWhatWasToldAndTheExchangeStatesTheNewShape() async throws {
        let guest = FakeShell()
        let model = model(screen: island(strip: 24), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        let first = try #require(model.edgesNeed)
        runtime.begin(told: first.payload)
        #expect(model.guestAreaKind == .whole)
        // A bigger strip: the shape that was told does not cover it.
        model.screen = island(strip: 34)
        #expect(await until { model.edgesLink.held == nil }, "the shape the boot was told no longer covers the scene")
        #expect(model.edgesLink.outcome == .boot && guest.commands.isEmpty)
        #expect(model.guestAreaKind == .bottom, "the camera is kept clear until Android is told the new shape")
        #expect(!model.edgesNoticeShowing, "nothing failed")
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let second = try #require(model.edgesNeed)
        #expect(second.payload != first.payload && guest.requests.map(\.payload) == [second.payload])
        #expect(model.guestAreaKind == .whole)
        runtime.end()
    }

    @Test func aSmallerNeedBeforeAndroidIsUpKeepsWhatWasToldAndTheExchangeStatesTheNeed() async throws {
        let guest = FakeShell()
        let model = model(screen: island(strip: 34), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        let first = try #require(model.edgesNeed)
        runtime.begin(told: first.payload)
        model.screen = island(strip: 24)
        await settled(model, guest)
        #expect(model.edgesLink.held == first.payload && model.guestAreaKind == .whole, "what was told covers the smaller shape")
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        #expect(guest.requests.map(\.payload) == [try #require(model.edgesNeed).payload])
        runtime.end()
    }

    @Test func aFailedFirstExchangeOfABootThatWasToldTakesTheAreaBackAndSaysSo() async throws {
        let guest = FakeShell()
        guest.behaviour = .notWritten
        let model = model(screen: ScreenFixtures.island(), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin(told: try #require(model.edgesNeed).payload)
        #expect(model.guestAreaKind == .whole && !model.edgesNoticeShowing)
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .failed })
        #expect(model.guestAreaKind == .safe && model.edgesNoticeShowing)
        runtime.end()
    }

    @Test func whatAndroidIsTakenToHoldIsHandedOnForTheNextBoot() async throws {
        let guest = FakeShell()
        let model = model(screen: island(strip: 24), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        var handed: [EdgesPayload?] = []
        runtime.heldChanged = { handed.append($0) }
        let first = try #require(model.edgesNeed)
        runtime.begin(told: first.payload)
        #expect(handed.isEmpty, "the boot's own start is the launch's to tell")
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        await settled(model, guest)
        #expect(handed.isEmpty, "the answer confirmed what the boot was told")
        // A bigger shape: the old one is forgotten while the new one is told, then the answer holds the new one.
        model.screen = island(strip: 34)
        #expect(await until { guest.requests.count == 2 && model.edgesLink.sending == nil })
        let second = try #require(model.edgesNeed)
        #expect(handed.count == 2 && handed[0] == nil && handed[1] == second.payload, "forgotten, then the new shape: \(handed)")
        // A smaller one that the held shape covers: it stays held until the answer moves it to the shape confirmed.
        model.screen = island(strip: 24)
        #expect(await until { guest.requests.count == 3 && model.edgesLink.sending == nil })
        #expect(handed.count == 3 && handed[2] == first.payload, "\(handed)")
        runtime.end()
        #expect(handed.count == 4 && handed[3] == nil, "the end of the run forgets it: \(handed)")
    }

    // MARK: A display that is not offered the Screen area

    /// What a person or Android can observe of a run: the option in force, how much the guest takes, what the
    /// exchange came to, the notice, the guest's rectangle, the size Home states, and what Android was sent.
    private struct Observed: Equatable {
        var inForce: ScreenArea
        var kind: EdgesAreaRule.Area
        var outcome: EdgesLink.Outcome
        var notice: EdgesNotice.Kind?
        var guestArea: CGRect?
        var statedGuestSize: CGSize?
        var sent: [EdgesPayload]
    }

    /// A run on `screen` that stores `stored`, up to the first answer or failure of the helper.
    private func observed(screen: ScreenReading, stored: ScreenArea, behaviour: FakeShell.Behaviour) async -> Observed {
        let guest = FakeShell()
        guest.behaviour = behaviour
        let model = model(screen: screen, area: stored)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        _ = await until { model.edgesLink.outcome != .none }
        await settled(model, guest)
        return Observed(
            inForce: model.areaInForce, kind: model.guestAreaKind, outcome: model.edgesLink.outcome,
            notice: model.edgesNoticeKind, guestArea: model.guestArea, statedGuestSize: model.statedGuestSize,
            sent: guest.requests.map(\.payload))
    }

    /// An iPhone with a home button is offered no screen area, so an install that never stored a choice runs
    /// there as it did while the default was Extend to bottom, in every respect: the same area, the same
    /// exchange (an `off`, which Android answers or not) and no notice when the exchange fails.
    @Test func aDisplayWithNoScreenAreaRunsTheDefaultAsExtendToBottomDid() async throws {
        let homeButton = ScreenFixtures.homeButtonPhone()
        #expect(!GuestEdges.isOffered(homeButton))
        let fresh = ScreenAreaPreference.defaultArea
        for behaviour in [FakeShell.Behaviour.helper, .notWritten] {
            let byDefault = await observed(screen: homeButton, stored: fresh, behaviour: behaviour)
            let extend = await observed(screen: homeButton, stored: .bottom, behaviour: behaviour)
            #expect(byDefault == extend, "\(behaviour): \(byDefault) against \(extend)")
            #expect(byDefault.inForce == .bottom && byDefault.guestArea == nil && byDefault.statedGuestSize == nil)
            #expect(byDefault.sent == [.off], "\(behaviour)")
            #expect(byDefault.notice == nil, "\(behaviour): a failed exchange says nothing where there is no choice")
        }
    }

    /// A display that offers the choice keeps the whole screen as the default and the notice after a failure: an
    /// island iPhone and the folding phone's cover.
    @Test func aDisplayWithAScreenAreaChoiceStillGetsTheNoticeOnTheDefault() async throws {
        let fresh = ScreenAreaPreference.defaultArea
        for (name, screen) in [("island", ScreenFixtures.island()), ("cover", ScreenFixtures.cover())] {
            #expect(GuestEdges.isOffered(screen), "\(name)")
            let failed = await observed(screen: screen, stored: fresh, behaviour: .notWritten)
            #expect(failed.inForce == .whole && failed.outcome == .failed, "\(name)")
            #expect(failed.kind == .safe && failed.notice == .keptToSafeArea, "\(name): \(failed)")
        }
        let answered = await observed(screen: ScreenFixtures.island(), stored: fresh, behaviour: .helper)
        #expect(answered.inForce == .whole && answered.kind == .whole && answered.notice == nil, "\(answered)")
    }

    // MARK: One follow-up, restarts and returns

    @Test func aChangeOfTheSceneDuringAnExchangeGivesExactlyOneFollowUp() async throws {
        let guest = FakeShell()
        let gate = Gate()
        guest.behaviour = .parked(gate)
        let model = model(screen: pad(corners: 32), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        // The corners grow twice while the answer is awaited: the shape that was sent is not what is needed.
        model.screen = pad(corners: 40)
        model.screen = pad(corners: 48)
        #expect(await until { model.edgesLink.again })
        #expect(guest.requests.count == 1, "one exchange runs at a time")
        gate.open()
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        #expect(guest.requests.count == 2)
        #expect(guest.requests[1].payload != guest.requests[0].payload && guest.requests[1].payload == model.edgesNeed?.payload)
        #expect(guest.requests[1].generation != guest.requests[0].generation && guest.requests[1].id != guest.requests[0].id)
        #expect(model.edgesLink.outcome == .told && model.guestArea != nil)
    }

    @Test func aBurstOfChangesOfTheSceneGivesOneExchange() async throws {
        let guest = FakeShell()
        let model = model(screen: pad(corners: 32), area: .whole)
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(100))
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        for corners: CGFloat in [40, 48, 56, 64] { model.screen = pad(corners: corners) }
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        #expect(guest.requests.count == 2)
        #expect(guest.requests[1].payload == model.edgesNeed?.payload)
    }

    @Test func aRestartDuringAnExchangeIgnoresItsLateAnswer() async throws {
        let guest = FakeShell()
        let gate = Gate()
        guest.behaviour = .parked(gate)
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        // Android restarts inside the process: the exchange of the old boot answers after the new one began.
        runtime.begin()
        gate.open()
        #expect(await until { guest.answered == 1 })
        await settled(model, guest)
        #expect(model.edgesLink.outcome == .none && model.guestArea == nil, "the old boot's answer says nothing of the new")
        #expect(guest.requests.count == 1)
        runtime.androidIsUp()
        #expect(await until { model.guestArea != nil })
        #expect(guest.requests.count == 2 && guest.requests[1].id != guest.requests[0].id)
    }

    @Test func aReturnToTheAppStatesTheShapeAgainAndTheGuestKeepsTheWholeScreen() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let whole = try #require(model.guestArea)
        let gate = Gate()
        guest.behaviour = .parked(gate)
        runtime.foreground()
        #expect(await until { guest.requests.count == 2 })
        #expect(model.guestArea == whole, "the guest stays while the shape is stated again")
        gate.open()
        await settled(model, guest)
        #expect(model.guestArea == whole && model.edgesLink.outcome == .told && !model.edgesNoticeShowing)
        #expect(guest.requests.count == 2 && guest.requests[1].id != guest.requests[0].id)
    }

    // MARK: Android going down

    /// An exchange waits for the guest's shell, Android begins to power off or restart (its console says so), and the
    /// shell is gone: what happens at the runtime, in the order the guest gives it.
    @Test func anExchangeThatRunsIntoAndroidGoingDownChangesNothingAndNothingMoreIsSentInTheBoot() async throws {
        let guest = FakeShell()
        let gate = Gate()
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        var lines: [String] = []
        runtime.log = { lines.append($0) }
        var handed: [EdgesPayload?] = []
        runtime.heldChanged = { handed.append($0) }
        let need = try #require(model.edgesNeed)
        runtime.begin(told: need.payload)
        guest.behaviour = .parkedUnreachable(gate)
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        #expect(model.guestAreaKind == .whole && model.edgesLink.sending != nil)
        // Android begins to go down while its first exchange is in flight, and its shell goes with it.
        runtime.androidGoingDown()
        #expect(model.edgesLink.sending == nil && model.edgesLink.goingDown, "the exchange is let go")
        gate.open()
        #expect(await until { guest.answered == 1 }, "the shell did end")
        await settled(model, guest)
        #expect(!model.edgesNoticeShowing && model.guestAreaKind == .whole, "no fallback is recorded or shown")
        #expect(model.edgesLink.outcome == .boot && model.edgesLink.held == need.payload, "what the boot came to stands")
        #expect(handed.isEmpty, "nothing is forgotten for the next boot: \(handed)")
        let said = lines.filter { $0.hasPrefix("EDGES:") }
        #expect(said == ["EDGES: Android is going down; the exchange in flight is let go"], "no failure is logged: \(lines)")
        // A return and a settle state nothing: the boot is going away.
        runtime.foreground()
        runtime.settleNow()
        await settled(model, guest)
        #expect(guest.requests.count == 1 && model.edgesLink.sending == nil && !model.edgesNoticeShowing)
        runtime.androidGoingDown()
        #expect(lines.filter { $0.hasPrefix("EDGES:") }.count == 1, "heard once")
        // The restart's boot starts clean, and is told what Android held.
        runtime.begin(told: model.edgesLink.held)
        #expect(!model.edgesLink.goingDown && model.edgesLink.outcome == .boot && model.guestAreaKind == .whole)
        guest.behaviour = .helper
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        #expect(guest.requests.count == 2)
        runtime.end()
    }

    @Test func aFailureBeforeAndroidGoesDownKeepsItsNoticeAndTheNextBootAsksAgain() async throws {
        let guest = FakeShell()
        guest.behaviour = .notWritten
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesNoticeShowing })
        runtime.androidGoingDown()
        #expect(model.edgesNoticeShowing && model.edgesLink.outcome == .failed, "a fallback of the running boot stays announced")
        runtime.foreground()
        await settled(model, guest)
        #expect(guest.requests.count == 1, "and nothing more is asked of it")
        guest.behaviour = .helper
        runtime.begin()
        #expect(!model.edgesNoticeShowing)
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        runtime.end()
    }

    @Test func androidGoingDownBeforeTheRunBeganOrAfterItEndedIsNoEvent() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.androidGoingDown()
        #expect(model.edgesLink == EdgesLink() && !runtime.link.goingDown, "no run, nothing to go down")
        runtime.begin()
        runtime.end()
        runtime.androidGoingDown()
        #expect(!runtime.link.goingDown)
    }

    @Test func aBootAndroidCompletesAgainAfterItBeganToGoDownIsAskedAgain() async throws {
        // A restart of Android's userspace, which the guest survives: its adb goes and returns.
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        runtime.androidGoingDown()
        runtime.foreground()
        await settled(model, guest)
        #expect(guest.requests.count == 1)
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 2 && model.edgesLink.outcome == .told && !model.edgesLink.goingDown })
        runtime.end()
    }

    @Test func aBootAndroidCompletesAgainWhileTheReadingsDisagreeIsToldTheShapeWhenTheSceneSettlesBackOnIt() async throws {
        // What the boot before sent is no record of what this one was told: the shape that settles back is the
        // first it is asked.
        let guest = FakeShell()
        let island = ScreenFixtures.island()
        let model = model(screen: island)
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(40))
        runtime.begin()
        var handed: [EdgesPayload?] = []
        runtime.heldChanged = { handed.append($0) }
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let shape = try #require(model.edgesNeed).payload
        runtime.androidGoingDown()
        // Android's boot completes again while the readings of the same display disagree, so nothing can be stated,
        // and the scene settles back on the same shape inside the same settle: a settle that ends on the shape the
        // boot before sent.
        var unsettled = island
        unsettled.cornersWindow = nil
        model.screen = unsettled
        #expect(model.edgesNeed == nil)
        runtime.androidIsUp()
        #expect(guest.requests.count == 1 && model.edgesLink.held == nil)
        #expect(handed == [shape, nil], "what Android held is no longer handed on for a restart: \(handed)")
        model.screen = island
        #expect(await until { guest.requests.count == 2 }, "the shape of the boot before is not this boot's record")
        #expect(await until { model.edgesLink.outcome == .told })
        #expect(guest.requests[1].payload == shape && model.edgesLink.covered(shape))
        runtime.end()
    }

    @Test func aBootAndroidCompletesAgainShowsItsFailureAfterTheDismissalOfTheOneBefore() async throws {
        // The person's dismissal was for the boot that went down (`EdgesRuntime.begin`): the boot that completes again
        // has its own notice.
        let guest = FakeShell()
        guest.behaviour = .notWritten
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesNoticeShowing })
        model.dismissEdgesNotice()
        #expect(!model.edgesNoticeShowing)
        runtime.androidGoingDown()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 2 && model.edgesLink.outcome == .failed })
        #expect(model.edgesNoticeShowing, "the new failure is announced")
        runtime.end()
    }

    // MARK: Without an answer, without a helper, after the run

    @Test func aFailureKeepsTheSafeAreaAndShowsTheNoticeOncePerBoot() async throws {
        let guest = FakeShell()
        guest.behaviour = .notWritten
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesNoticeShowing })
        #expect(model.edgesNoticeKind == .keptToSafeArea && model.guestArea == nil)
        model.dismissEdgesNotice()
        #expect(!model.edgesNoticeShowing)
        // A later failure in the same boot says nothing more.
        runtime.foreground()
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        #expect(model.edgesLink.outcome == .failed && !model.edgesNoticeShowing)
        // The next run begins with the notice free and nothing told.
        model.edgesRunBegan()
        #expect(model.edgesLink == EdgesLink() && !model.edgesNoticeDismissed)
    }

    @Test func anAdbShellThatCannotBeReachedShowsTheNoticeAndTheNextReturnTriesAgain() async throws {
        let guest = FakeShell()
        guest.behaviour = .unreachable
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesNoticeShowing })
        #expect(model.guestArea == nil)
        guest.behaviour = .helper
        runtime.foreground()
        #expect(await until { model.guestArea != nil })
        #expect(!model.edgesNoticeShowing && model.edgesLink.outcome == .told)
    }

    @Test func aReleaseWithoutTheHelperMakesNoCallAtAll() async throws {
        let guest = FakeShell()
        let model = model(displayEdges: 0, screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        runtime.foreground()
        model.screen = ScreenFixtures.pad()
        await settled(model, guest)
        runtime.foreground()
        await settled(model, guest)
        #expect(guest.commands.isEmpty)
        #expect(model.edgesNeed == nil && !model.edgesNoticeShowing)
    }

    @Test func nothingIsSentAfterTheRunEnds() async throws {
        let guest = FakeShell()
        let model = model(screen: pad(corners: 32), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        runtime.end()
        #expect(model.edgesLink.outcome == .none && model.edgesLink.sending == nil)
        model.screen = pad(corners: 48)
        runtime.foreground()
        runtime.androidIsUp()
        await settled(model, guest)
        #expect(guest.requests.count == 1 && model.guestArea == nil)
    }

    @Test func nothingReachesTheShellWhenTheRunEndsInTheTurnAndroidIsUp() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        runtime.end()
        await settled(model, guest)
        #expect(guest.commands.isEmpty, "the exchange was cancelled before it started")
        #expect(model.edgesLink.outcome == .none && model.guestArea == nil)
    }

    @Test func aBootThatBeginsInTheTurnOfAnotherSendsOnlyItsOwnExchange() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        await settled(model, guest)
        #expect(guest.commands.count == 1, "the first boot's exchange never reached the shell")
        #expect(model.guestArea != nil)
    }

    // MARK: What the link was told

    @Test func aShapeSeenBeforeAndroidWasUpIsStatedWhenItSettlesAgain() async throws {
        let guest = FakeShell()
        let island = ScreenFixtures.island()
        let model = model(screen: island)
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(40))
        // The shape is read at the start, and Android finishes booting while the readings disagree: the link is
        // told nothing, so the settle back to the same shape is the first time it is told.
        runtime.begin()
        var unsettled = island
        unsettled.cornersWindow = nil
        model.screen = unsettled
        #expect(model.edgesNeed == nil)
        runtime.androidIsUp()
        try await Task.sleep(for: .milliseconds(6))
        model.screen = island
        #expect(await until { guest.requests.count == 1 })
        #expect(await until { model.guestArea != nil })
        #expect(model.edgesLink.outcome == .told && guest.requests.first?.payload == model.edgesNeed?.payload)
    }

    @Test func aShapeStatedForAnotherDisplayOwesTheFollowUpOfTheDisplayTheSceneIsBackOn() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(80))
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let coverNeed = try #require(model.edgesNeed).payload
        // The phone opens and the application is returned to: the inner display's shape is stated, and the
        // phone folds again before the answer comes.
        let gate = Gate()
        guest.behaviour = .parked(gate)
        model.fold = ScreenFixtures.inner().fold
        model.screen = ScreenFixtures.inner()
        runtime.foreground()
        #expect(await until { guest.requests.count == 2 })
        model.fold = ScreenFixtures.cover().fold
        model.screen = ScreenFixtures.cover()
        // The cover's shape settles while the inner display's exchange runs: it is owed.
        #expect(await until { model.edgesLink.again })
        gate.open()
        #expect(await until { guest.requests.count == 3 })
        await settled(model, guest)
        #expect(guest.requests[2].payload == coverNeed && model.edgesLink.covered(coverNeed))
        #expect(model.edgesLink.outcome == .told)
    }

    @Test func aReturnWhileTheReadingsDisagreeOwesItsRecheckEvenWhenTheSettleIsTheShapeThatWasTold() async throws {
        let guest = FakeShell()
        let island = ScreenFixtures.island()
        let model = model(screen: island)
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(40))
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        // The application is returned to while the readings disagree: nothing can be stated, and the settle that
        // follows, on the very shape that was told, is the return's recheck.
        var unsettled = island
        unsettled.cornersWindow = nil
        model.screen = unsettled
        #expect(model.edgesNeed == nil)
        runtime.foreground()
        try await Task.sleep(for: .milliseconds(6))
        model.screen = island
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        #expect(guest.requests.count == 2 && model.edgesLink.outcome == .told)
        #expect(guest.requests.dropFirst().first?.payload == model.edgesNeed?.payload)
        runtime.end()
    }

    @Test func aReturnQueuedBehindAnExchangeOwesItsRecheckWhenTheReplyFindsNoNeed() async throws {
        let guest = FakeShell()
        let island = ScreenFixtures.island()
        let model = model(screen: island)
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(40))
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let gate = Gate()
        guest.behaviour = .parked(gate)
        runtime.foreground()
        #expect(await until { guest.requests.count == 2 })
        // A second return is queued behind the first one's recheck, whose reply comes while the readings disagree:
        // nothing can be stated at the hand-off, and the settle back to the shape that was told is the recheck.
        runtime.foreground()
        #expect(model.edgesLink.again)
        var unsettled = island
        unsettled.cornersWindow = nil
        model.screen = unsettled
        gate.open()
        #expect(await until { model.edgesLink.sending == nil })
        await settled(model, guest)
        #expect(guest.requests.count == 2, "nothing could be stated at the hand-off")
        model.screen = island
        #expect(await until { guest.requests.count == 3 }, "the second return is rechecked")
        runtime.end()
    }

    /// The island's screen with a strip of another height under its safe area: a bigger shape or a smaller one.
    private func island(strip: CGFloat) -> ScreenReading {
        let size = CGSize(width: 402, height: 874)
        return ScreenReading(
            device: .phone, window: CGRect(origin: .zero, size: size),
            safeArea: CGRect(x: 0, y: 62, width: 402, height: size.height - 62 - strip),
            corners: .uniform(62), cornersWindow: size, model: "iPhone19,2", nativeScale: 3)
    }

    @Test func aShapeQueuedBehindAnExchangeIsNotToldUntilItIsSent() async throws {
        // The shape settles while the re-check of the one before runs, whose reply comes while the readings
        // disagree: nothing is sent for it, so it is stated when it settles again. The same for a bigger shape and
        // for a smaller one that the first covers.
        for (first, second) in [(CGFloat(34), CGFloat(24)), (24, 34)] {
            let guest = FakeShell()
            let model = model(screen: island(strip: first))
            let runtime = runtime(for: model, guest: guest, settle: .milliseconds(40))
            runtime.begin()
            runtime.androidIsUp()
            #expect(await until { model.edgesLink.outcome == .told })
            let gate = Gate()
            guest.behaviour = .parked(gate)
            runtime.foreground()
            #expect(await until { guest.requests.count == 2 })
            model.screen = island(strip: second)
            let need = try #require(model.edgesNeed).payload
            #expect(need != guest.requests.first?.payload, "\(first) then \(second)")
            #expect(await until { model.edgesLink.again })
            var unsettled = island(strip: second)
            unsettled.cornersWindow = nil
            model.screen = unsettled
            gate.open()
            #expect(await until { model.edgesLink.sending == nil })
            await settled(model, guest)
            #expect(guest.requests.count == 2, "no need at the hand-off: nothing is sent")
            model.screen = island(strip: second)
            #expect(await until { guest.requests.count == 3 }, "\(first) then \(second)")
            #expect(guest.requests.dropFirst(2).first?.payload == need)
            await settled(model, guest)
            #expect(model.edgesLink.outcome == .told && model.edgesLink.covered(need))
            runtime.end()
        }
    }

    /// The island's screen with its readings disagreeing: no shape is needed.
    private func unsettledIsland(strip: CGFloat) -> ScreenReading {
        var reading = island(strip: strip)
        reading.cornersWindow = nil
        return reading
    }

    @Test func aSettleQueuedBehindARecheckOwesTheShapeSentBeforeWhenTheSceneSettlesBackOnIt() async throws {
        // The 24 pt strip's shape is told and a return rechecks it. The scene settles on the 34 pt strip's, which the
        // first does not cover (what was held is forgotten): it is queued. The recheck's reply comes while the
        // readings disagree, so nothing is sent for the queued one. The scene settling back on the first shape is
        // the check owed since the queued settle, not a shape that was served.
        let guest = FakeShell()
        let model = model(screen: island(strip: 24))
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(40))
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let first = try #require(model.edgesNeed).payload
        let gate = Gate()
        guest.behaviour = .parked(gate)
        runtime.foreground()
        #expect(await until { guest.requests.count == 2 })
        model.screen = island(strip: 34)
        #expect(await until { model.edgesLink.again })
        #expect(model.edgesLink.held == nil, "the first shape does not cover the second")
        model.screen = unsettledIsland(strip: 34)
        gate.open()
        #expect(await until { model.edgesLink.sending == nil })
        await settled(model, guest)
        #expect(guest.requests.count == 2, "no need at the hand-off: nothing is sent")
        model.screen = island(strip: 24)
        #expect(await until { guest.requests.count == 3 })
        await settled(model, guest)
        #expect(guest.requests.dropFirst(2).first?.payload == first)
        #expect(model.edgesLink.outcome == .told && model.edgesLink.covered(first))
        #expect(model.guestAreaKind == .whole)
        runtime.end()
    }

    @Test func aSmallerSettleQueuedBehindARecheckOwesACheckWhenTheSceneSettlesBackOnTheShapeSentBefore() async throws {
        // The covered order: the 34 pt strip's shape is told and rechecked, the scene settles on the 24 pt strip's,
        // which it covers (what was held is kept) and which is queued; the reply finds no need; the scene settles
        // back. Whole screen stands on what the recheck sampled, so the check after the queued settle is owed.
        let guest = FakeShell()
        let model = model(screen: island(strip: 34))
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(40))
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let first = try #require(model.edgesNeed).payload
        let gate = Gate()
        guest.behaviour = .parked(gate)
        runtime.foreground()
        #expect(await until { guest.requests.count == 2 })
        model.screen = island(strip: 24)
        #expect(await until { model.edgesLink.again })
        #expect(model.edgesLink.held == first, "the first shape covers the second")
        model.screen = unsettledIsland(strip: 24)
        gate.open()
        #expect(await until { model.edgesLink.sending == nil })
        await settled(model, guest)
        #expect(guest.requests.count == 2, "no need at the hand-off: nothing is sent")
        model.screen = island(strip: 34)
        #expect(await until { guest.requests.count == 3 }, "an exchange after the queued settle")
        await settled(model, guest)
        #expect(guest.requests.dropFirst(2).first?.payload == first)
        #expect(model.edgesLink.outcome == .told && model.edgesLink.covered(first))
        #expect(model.guestAreaKind == .whole)
        runtime.end()
    }

    @Test func aSettleOnTheShapeThatCoversWhatRunsOwesTheShapeThatRanWhenTheSceneSettlesBackOnIt() async throws {
        // No return: the 34 pt strip's shape is told, the scene settles on the 24 pt strip's and it is sent; while
        // it runs the scene settles on the 34 pt strip's again, which what runs does not cover (what was held is
        // forgotten). The reply comes while the readings disagree, and the scene settles back on the 24 pt strip's.
        let guest = FakeShell()
        let model = model(screen: island(strip: 34))
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(40))
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let gate = Gate()
        guest.behaviour = .parked(gate)
        model.screen = island(strip: 24)
        #expect(await until { guest.requests.count == 2 })
        let second = try #require(model.edgesNeed).payload
        model.screen = island(strip: 34)
        #expect(await until { model.edgesLink.again })
        #expect(model.edgesLink.held == nil, "what runs does not cover the need")
        model.screen = unsettledIsland(strip: 34)
        gate.open()
        #expect(await until { model.edgesLink.sending == nil })
        await settled(model, guest)
        #expect(guest.requests.count == 2, "no need at the hand-off: nothing is sent")
        model.screen = island(strip: 24)
        #expect(await until { guest.requests.count == 3 })
        await settled(model, guest)
        #expect(guest.requests.dropFirst(2).first?.payload == second)
        #expect(model.edgesLink.outcome == .told && model.edgesLink.covered(second))
        #expect(model.guestAreaKind == .whole)
        runtime.end()
    }

    @Test func aSettleWithNoNeedQueuedBehindTheBootExchangeOwesTheShapeWhenTheSceneSettlesBackOnIt() async throws {
        // The boot's exchange runs while the readings disagree for a whole settle: the settle finds no need and
        // queues behind the exchange, whose success is then overtaken and raises nothing. The scene settling back on
        // the shape that was sent is the check owed since that settle, not a shape that was served.
        let guest = FakeShell()
        let model = model(screen: island(strip: 24))
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(40))
        let gate = Gate()
        guest.behaviour = .parked(gate)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        let need = try #require(model.edgesNeed).payload
        model.screen = unsettledIsland(strip: 24)
        #expect(await until { model.edgesLink.again }, "the settle with no need queued behind the exchange")
        gate.open()
        #expect(await until { model.edgesLink.sending == nil })
        await settled(model, guest)
        #expect(guest.requests.count == 1, "no need at the hand-off: nothing is sent")
        #expect(model.edgesLink.outcome == .none && model.guestAreaKind == .safe, "an overtaken answer raises nothing")
        model.screen = island(strip: 24)
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        #expect(guest.requests.dropFirst().first?.payload == need)
        #expect(model.edgesLink.outcome == .told && model.edgesLink.covered(need))
        #expect(model.guestAreaKind == .whole)
        runtime.end()
    }

    @Test func aNoticeIsClearedWhenAReturnIsAnsweredAfterASettleWithNoNeedQueuedBehindIt() async throws {
        // After an announced failure a return sends the shape again, and a settle with no need queues behind it, so
        // that its success is overtaken and leaves the outcome failed. The settle back on the shape sent is the check
        // owed, and its answer takes the notice away.
        let guest = FakeShell()
        guest.behaviour = .notWritten
        let model = model(screen: island(strip: 24))
        let runtime = runtime(for: model, guest: guest, settle: .milliseconds(40))
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesNoticeShowing })
        let need = try #require(model.edgesNeed).payload
        let gate = Gate()
        guest.behaviour = .parked(gate)
        runtime.foreground()
        #expect(await until { guest.requests.count == 2 })
        model.screen = unsettledIsland(strip: 24)
        #expect(await until { model.edgesLink.again }, "the settle with no need queued behind the return's exchange")
        gate.open()
        #expect(await until { model.edgesLink.sending == nil })
        await settled(model, guest)
        #expect(guest.requests.count == 2, "no need at the hand-off: nothing is sent")
        #expect(model.edgesLink.outcome == .failed && model.edgesNoticeShowing, "an overtaken answer clears nothing")
        model.screen = island(strip: 24)
        #expect(await until { guest.requests.count == 3 })
        await settled(model, guest)
        #expect(guest.requests.dropFirst(2).first?.payload == need)
        #expect(model.edgesLink.outcome == .told && !model.edgesNoticeShowing)
        #expect(model.guestAreaKind == .whole)
        runtime.end()
    }

    // MARK: The scene while it changes

    /// The waits of the settle, which a test ends one at a time.
    @MainActor final class Timers {
        var pending: [CheckedContinuation<Void, Never>] = []
        func end() { while !pending.isEmpty { pending.removeFirst().resume() } }
    }

    @Test func aChangeAndItsUndoInsideTheSettleRestartTheQuietInterval() async throws {
        let guest = FakeShell()
        let model = model(screen: pad(corners: 32), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        let timers = Timers()
        runtime.sleep = { _ in await withCheckedContinuation { timers.pending.append($0) } }
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        // B, then C and B again before the wait that B started ends: the readings agree with those that began it,
        // and are not quiet.
        model.screen = pad(corners: 40)
        #expect(await until { timers.pending.count == 1 })
        model.screen = pad(corners: 48)
        model.screen = pad(corners: 40)
        timers.pending.removeFirst().resume()
        #expect(await until { timers.pending.count == 1 }, "another quiet interval is waited")
        #expect(guest.requests.count == 1, "nothing is sent before it ends")
        timers.pending.removeFirst().resume()
        #expect(await until { guest.requests.count == 2 })
        #expect(guest.requests[1].payload == model.edgesNeed?.payload)
        runtime.end()
        timers.end()
    }

    @Test func aChangeOfTheBottomDeferralAfterTheFirstShapeIsStatedLikeAnyChangeOfTheScene() async throws {
        // The runtime watches the scene before it has a screen: what it needs is read again from every input.
        let guest = FakeShell()
        let model = model(screen: nil)
        model.sessionDefersBottomEdge = false
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        model.screen = ScreenFixtures.island()
        #expect(await until { model.edgesLink.outcome == .told })
        let first = try #require(model.edgesNeed).payload
        model.sessionDefersBottomEdge = true
        let second = try #require(model.edgesNeed).payload
        #expect(first != second)
        #expect(await until { guest.requests.count == 2 }, "the shape of the new deferral is stated")
        #expect(guest.requests.dropFirst().first?.payload == second)
        runtime.end()
    }

    @Test func aChangeOfTheBottomDeferralInsideTheSettleOfTheFirstShapeRestartsTheQuietInterval() async throws {
        let guest = FakeShell()
        let model = model(screen: nil)
        model.sessionDefersBottomEdge = false
        let runtime = runtime(for: model, guest: guest)
        let timers = Timers()
        runtime.sleep = { _ in await withCheckedContinuation { timers.pending.append($0) } }
        runtime.begin()
        runtime.androidIsUp()
        model.screen = ScreenFixtures.island()
        #expect(await until { timers.pending.count == 1 })
        model.sessionDefersBottomEdge = true
        timers.pending.removeFirst().resume()
        #expect(await until({ timers.pending.count == 1 }, for: .seconds(2)), "another quiet interval is waited")
        #expect(guest.requests.isEmpty, "nothing is sent at the first expiry")
        timers.pending.removeFirst().resume()
        #expect(await until { guest.requests.count == 1 })
        #expect(guest.requests.first?.payload == model.edgesNeed?.payload)
        runtime.end()
        timers.end()
    }

    @Test func aTriggerWhileTheReadingsDisagreeStatesNothingAndTheSettleStatesTheNeed() async throws {
        let guest = FakeShell()
        var reading = ScreenFixtures.island()
        reading.cornersWindow = CGSize(width: 874, height: 402)
        let model = model(screen: reading)
        let runtime = runtime(for: model, guest: guest)
        #expect(model.edgesNeed == nil)
        runtime.begin()
        runtime.androidIsUp()
        runtime.foreground()
        await settled(model, guest)
        #expect(guest.requests.isEmpty && model.guestArea == nil, "Android is up and no shape is needed yet")
        model.screen = ScreenFixtures.island()
        #expect(await until { model.guestArea != nil })
        #expect(guest.requests.count == 1 && guest.requests[0].payload == model.edgesNeed?.payload)
    }

    @Test func theCoverSequenceFollowsTheFoldAndTheGuestKeepsWhatItWasToldMeanwhile() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        let coverFold = try #require(ScreenFixtures.cover().fold)
        let waiting = try #require(model.sessionPlan)
        let safe = waiting.guest
        // Beside the camera's column the keys are the closed ones of an edge, their handle alone in it.
        #expect(waiting.keys == .edge, "before the answer the keys are \(waiting.keys)")
        runtime.begin()
        runtime.androidIsUp()
        // The cover: the camera's column is told, then the guest takes the whole cover, and the keys stay the
        // closed keys of the edge, where they were.
        #expect(await until { model.edgesLink.outcome == .told })
        let whole = try #require(SessionPlan(coverFold, area: .whole, housingCovered: true)).guest
        #expect(model.sessionPlan?.guest == whole && whole != safe)
        #expect(model.sessionPlan?.keys == .edge)
        // The phone opens: the inner display has no housing, and its area is Extend to bottom's, which the guest
        // takes at once, as Android has been told before; the shape the display needs is stated all the same.
        let gate = Gate()
        guest.behaviour = .parked(gate)
        let innerFold = try #require(ScreenFixtures.inner().fold)
        let inner = try #require(SessionPlan(innerFold, area: .bottom, housingCovered: false)).guest
        let innerSafe = try #require(SessionPlan(innerFold, area: .safeArea, housingCovered: false)).guest
        model.fold = innerFold
        model.screen = ScreenFixtures.inner()
        #expect(await until { guest.requests.count == 2 })
        #expect(model.sessionPlan?.guest == inner && inner != innerSafe, "the inner display's area while its shape is stated")
        #expect(model.sessionPlan?.keys == .edge, "the inner display's keys are on an edge")
        gate.open()
        await settled(model, guest)
        #expect(guest.requests.count == 2 && model.edgesLink.outcome == .told)
        #expect(model.sessionPlan?.guest == inner && !model.edgesNoticeShowing)
    }

    /// Under Whole screen the cover's keys are the closed ones of its edge from the start of a run, through the
    /// exchange that is pending (a fold to the inner display and back included) and its answer, at one place. Only
    /// an exchange that fails gives them their column, until the next one is answered.
    @Test func theCoversKeysAreTheClosedOnesFromTheStartAndTheColumnComesOnlyAfterAFailedExchange() async throws {
        let guest = FakeShell()
        let gate = Gate()
        guest.behaviour = .parked(gate)
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        let coverFold = try #require(ScreenFixtures.cover().fold)
        let innerFold = try #require(ScreenFixtures.inner().fold)
        let start = try #require(model.sessionPlan)
        #expect(start.keys == .edge, "before the run the keys are \(start.keys)")
        runtime.begin()
        #expect(model.sessionPlan?.keys == .edge, "at the boot the keys are \(String(describing: model.sessionPlan?.keys))")
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        #expect(model.edgesLink.outcome == .none && model.edgesLink.sending != nil, "the exchange is pending")
        #expect(model.sessionPlan?.keys == .edge && model.sessionPlan?.keysFrame == start.keysFrame, "pending")
        // A fold to the inner display and back while it is pending.
        model.fold = innerFold
        model.screen = ScreenFixtures.inner()
        #expect(model.sessionPlan?.keys == .edge, "bent open, the keys are \(String(describing: model.sessionPlan?.keys))")
        model.fold = coverFold
        model.screen = ScreenFixtures.cover()
        #expect(model.sessionPlan?.keys == .edge && model.sessionPlan?.keysFrame == start.keysFrame, "folded back")
        gate.open()
        await settled(model, guest)
        #expect(model.edgesLink.outcome == .told)
        #expect(model.sessionPlan?.keys == .edge && model.sessionPlan?.keysFrame == start.keysFrame, "answered")
        #expect(model.sessionPlan?.guest == coverFold.window, "answered, the guest has the whole cover")
        // An exchange that fails: the column, beside the guest, which is kept to the safe area.
        guest.behaviour = .notWritten
        runtime.foreground()
        #expect(await until { model.edgesLink.outcome == .failed })
        if case .rail = model.sessionPlan?.keys {} else { Issue.record("failed, the keys are \(String(describing: model.sessionPlan?.keys))") }
        #expect(model.edgesNoticeShowing)
        // The next exchange, answered: the closed keys again.
        guest.behaviour = .helper
        runtime.foreground()
        #expect(await until { model.edgesLink.outcome == .told })
        #expect(model.sessionPlan?.keys == .edge && model.sessionPlan?.keysFrame == start.keysFrame, "answered again")
        runtime.end()
    }

    @Test func aDismissedNoticeComesBackWhenAndroidRestartsInPlaceAndTheExchangeFailsAgain() async throws {
        let guest = FakeShell()
        guest.behaviour = .notWritten
        let model = model(screen: ScreenFixtures.island())
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesNoticeShowing })
        model.dismissEdgesNotice()
        #expect(!model.edgesNoticeShowing)
        // Android restarts in place and fails again: the dismissal was for the boot before.
        runtime.begin()
        #expect(!model.edgesNoticeDismissed && !model.edgesNoticeShowing, "nothing is announced until the boot fails")
        runtime.androidIsUp()
        #expect(await until { model.edgesNoticeShowing })
        #expect(model.edgesNoticeKind == .keptToSafeArea)
        // Dismissed again, it holds for this boot.
        model.dismissEdgesNotice()
        runtime.foreground()
        #expect(await until { guest.requests.count == 3 })
        await settled(model, guest)
        #expect(model.edgesLink.outcome == .failed && !model.edgesNoticeShowing)
    }

    // MARK: A fold while an exchange is in flight

    /// The phone opens, or closes: the readings of the inner display, or of the cover.
    private func fold(_ model: AppModel, open: Bool) {
        let reading = open ? ScreenFixtures.inner() : ScreenFixtures.cover()
        model.fold = reading.fold
        model.screen = reading
    }

    /// A runtime whose settle waits until the test ends it, so that what happens before the settle ends is not a
    /// matter of how long the test takes.
    private func runtimeWithHeldSettle(for model: AppModel, guest: FakeShell) -> (EdgesRuntime, Timers) {
        let runtime = runtime(for: model, guest: guest)
        let timers = Timers()
        runtime.sleep = { _ in await withCheckedContinuation { timers.pending.append($0) } }
        return (runtime, timers)
    }

    @Test func aFoldDuringAnExchangeOvertakesItAtOnceAndAnAnswerInsideTheSettleRaisesNothing() async throws {
        let guest = FakeShell()
        let gate = Gate()
        guest.behaviour = .parked(gate)
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        // The phone opens while the cover's shape is awaited: the exchange states what the scene no longer needs.
        fold(model, open: true)
        #expect(await until { model.edgesLink.again && timers.pending.count == 1 }, "overtaken while the settle still waits")
        // Android answers inside the settle, for the cover: that says nothing of the inner display.
        gate.open()
        #expect(await until { guest.answered == 1 && model.edgesLink.sending == nil })
        #expect(model.edgesLink.outcome == .none && model.edgesLink.held == nil)
        #expect(model.guestAreaKind == .safe, "the answer of the cover does not grow the inner display's guest")
        #expect(guest.requests.count == 1, "the settle states the shape")
        // The settle states the inner display's shape.
        timers.end()
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        let second = try #require(guest.requests.dropFirst().first)
        #expect(second.payload == model.edgesNeed?.payload && second.payload != guest.requests[0].payload)
        #expect(model.edgesLink.outcome == .told && !model.edgesNoticeShowing)
        runtime.end()
    }

    /// The answer resumes before the look that the fold queued: the look is held (`EdgesRuntime.scheduleLook`) until
    /// the answer has been judged, so the answer is the first to run in every run, not by the order of the turns.
    @Test func anAnswerThatResumesBeforeTheLookAtAFoldIsJudgedAfterTheFold() async throws {
        let guest = FakeShell()
        let gate = Gate()
        guest.behaviour = .parked(gate)
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        var queued: [@MainActor () -> Void] = []
        runtime.scheduleLook = { queued.append($0) }
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        gate.open()
        fold(model, open: true)
        #expect(!queued.isEmpty, "the fold queued its look for a turn of its own")
        #expect(await until { guest.answered == 1 && model.edgesLink.sending == nil })
        // The look of the fold's own turn has not run: the answer was judged by the look just before it.
        #expect(model.edgesLink.outcome == .none && model.edgesLink.held == nil, "the cover's answer is not the inner display's")
        #expect(model.guestAreaKind == .safe, "it does not grow the inner display's guest")
        #expect(guest.requests.count == 1 && timers.pending.count == 1, "the settle states the shape")
        for look in queued { look() }
        #expect(guest.requests.count == 1 && timers.pending.count == 1, "the look that came after the answer changes nothing")
        timers.end()
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        let second = try #require(guest.requests.dropFirst().first)
        #expect(second.payload == model.edgesNeed?.payload && second.payload != guest.requests[0].payload)
        #expect(model.edgesLink.outcome == .told && !model.edgesNoticeShowing)
        runtime.end()
    }

    /// As above, for a refusal: the look of the fold's own turn is held until the answer has been judged.
    @Test func aRefusalThatResumesBeforeTheLookAtAFoldIsNoFailureOfTheNewDisplay() async throws {
        let guest = FakeShell()
        let gate = Gate()
        guest.behaviour = .parkedRefusal(gate)
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        var queued: [@MainActor () -> Void] = []
        runtime.scheduleLook = { queued.append($0) }
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        gate.open()
        fold(model, open: true)
        #expect(await until { guest.answered == 1 && model.edgesLink.sending == nil })
        #expect(model.edgesLink.outcome != .failed && !model.edgesNoticeShowing, "no notice on the inner display for the cover's refusal")
        #expect(guest.requests.count == 1 && timers.pending.count == 1, "the settle states the shape")
        for look in queued { look() }
        timers.end()
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        let second = try #require(guest.requests.dropFirst().first)
        #expect(second.payload == model.edgesNeed?.payload)
        #expect(model.edgesLink.outcome == .told && !model.edgesNoticeShowing)
        runtime.end()
    }

    @Test func aRefusalForTheDisplayThatWasFoldedAwayIsNoFailureOfTheNewOne() async throws {
        let guest = FakeShell()
        let gate = Gate()
        guest.behaviour = .parkedRefusal(gate)
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        fold(model, open: true)
        #expect(await until { model.edgesLink.again && timers.pending.count == 1 }, "overtaken while the settle still waits")
        gate.open()
        #expect(await until { guest.answered == 1 && model.edgesLink.sending == nil })
        #expect(model.edgesLink.outcome != .failed && !model.edgesNoticeShowing, "no notice for the cover's refusal")
        timers.end()
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        #expect(model.edgesLink.outcome == .told && !model.edgesNoticeShowing)
        let second = try #require(guest.requests.dropFirst().first)
        #expect(second.payload == model.edgesNeed?.payload)
        runtime.end()
    }

    @Test func aFoldAndItsUndoDuringAnExchangeThatIsRefusedStillStatesTheShapeAgain() async throws {
        let guest = FakeShell()
        let gate = Gate()
        guest.behaviour = .parkedRefusal(gate)
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        // Open and close again, with the cover's shape in flight; its refusal comes after.
        fold(model, open: true)
        #expect(await until { model.edgesLink.again && timers.pending.count == 1 }, "overtaken while the settle still waits")
        fold(model, open: false)
        gate.open()
        // The undo is another change inside the settle: the wait that was started ends without quiet, and another
        // one begins.
        timers.end()
        #expect(await until { timers.pending.count == 1 && guest.answered == 1 })
        #expect(guest.requests.count == 1, "nothing is sent before the quiet interval ends")
        timers.end()
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        let second = try #require(guest.requests.dropFirst().first)
        #expect(second.payload == guest.requests[0].payload && second.payload == model.edgesNeed?.payload)
        #expect(model.edgesLink.outcome == .told && !model.edgesNoticeShowing && model.guestAreaKind == .whole)
        runtime.end()
    }

    /// The fold and its undo come in one turn, before the look that the fold queued: the scene is back on the
    /// cover when that look runs, so the change is seen only by the look at the undo, which finds the inner
    /// display's readings still in the model.
    @Test func aFoldAndItsUndoInOneTurnDuringAnExchangeOvertakeItAtTheUndo() async throws {
        let guest = FakeShell()
        let gate = Gate()
        guest.behaviour = .parkedRefusal(gate)
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 1 })
        fold(model, open: true)
        fold(model, open: false)
        #expect(await until { model.edgesLink.again && timers.pending.count == 1 }, "overtaken while the settle still waits")
        gate.open()
        #expect(await until { guest.answered == 1 && model.edgesLink.sending == nil })
        #expect(model.edgesLink.outcome != .failed && !model.edgesNoticeShowing, "the refusal was for the exchange that was overtaken")
        timers.end()
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        let second = try #require(guest.requests.dropFirst().first)
        #expect(second.payload == guest.requests[0].payload && second.payload == model.edgesNeed?.payload)
        #expect(model.edgesLink.outcome == .told && !model.edgesNoticeShowing && model.guestAreaKind == .whole)
        runtime.end()
    }

    // MARK: A shape held while nothing runs

    /// Lets the settle end, as often as it waits again after a change that came inside it.
    private func endSettle(_ timers: Timers, until condition: @MainActor () -> Bool) async -> Bool {
        await until {
            timers.end()
            return condition()
        }
    }

    /// An answer that an overtaking trigger left held leaves a shape and nothing in flight. The scene then needs a
    /// bigger shape and again the one held: Android may have lost it meanwhile (an outside loss is no event of the
    /// host's), so the area is not raised again by what was held before. The settle states the shape and raises it.
    @Test func aShapeLeftHeldByAnOvertakenAnswerIsForgottenWhenTheSceneNeedsMoreAndNotRaisedAgainByTheUndo() async throws {
        let guest = FakeShell()
        let model = model(screen: island(strip: 34))
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        var handed: [EdgesPayload?] = []
        runtime.heldChanged = { handed.append($0) }
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let big = try #require(model.edgesNeed).payload
        // The strip gets shorter: a smaller shape, which the bigger one covers, waits for its settle. A return
        // states it, and a second one overtakes that exchange, whose answer comes while the scene settles.
        model.screen = island(strip: 24)
        let small = try #require(model.edgesNeed).payload
        #expect(small != big && model.edgesLink.covered(small))
        #expect(await until { timers.pending.count == 1 })
        let gate = Gate()
        guest.behaviour = .parked(gate)
        runtime.foreground()
        #expect(await until { guest.requests.count == 2 })
        runtime.foreground()
        #expect(model.edgesLink.again)
        gate.open()
        #expect(await until { guest.answered == 2 && model.edgesLink.sending == nil })
        #expect(model.edgesLink.held == small && model.edgesLink.outcome == .told && guest.requests.count == 2)
        #expect(model.guestAreaKind == .whole)
        // The strip grows back, and gets shorter again inside the settle.
        model.screen = island(strip: 34)
        #expect(await until({ model.edgesLink.held == nil }, for: .seconds(2)), "what is held does not cover the bigger shape")
        #expect(model.guestAreaKind == .bottom)
        #expect(handed.count == 3 && handed[2] == nil, "an in-place restart is told nothing meanwhile: \(handed)")
        model.screen = island(strip: 24)
        #expect(model.guestAreaKind == .bottom, "not raised by what was held before the bigger shape")
        #expect(model.edgesLink.held == nil)
        // The settle states the shape, and the area rises on its answer.
        #expect(await endSettle(timers) { guest.requests.count == 3 })
        await settled(model, guest)
        #expect(guest.requests[2].payload == small)
        #expect(model.edgesLink.held == small && model.guestAreaKind == .whole)
        #expect(handed.count == 4 && handed[3] == small, "told again once the answer holds it: \(handed)")
        runtime.end()
    }

    /// The scene needs a shape the one held does not cover for a moment and then the shape that was held, with
    /// nothing in flight and nothing lost: the shape is stated again when the settle ends, though the link was last
    /// told that very shape.
    @Test func aShapeForgottenForASceneThatPassedIsStatedAgainWhenTheSceneSettlesBackOnIt() async throws {
        let guest = FakeShell()
        let model = model(screen: island(strip: 24))
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let small = try #require(model.edgesNeed).payload
        model.screen = island(strip: 34)
        #expect(await until({ model.edgesLink.held == nil }, for: .seconds(2)))
        #expect(model.guestAreaKind == .bottom)
        model.screen = island(strip: 24)
        #expect(model.guestAreaKind == .bottom && guest.requests.count == 1, "nothing is sent before the settle ends")
        #expect(await endSettle(timers) { guest.requests.count == 2 }, "the shape is stated again, not taken for told")
        await settled(model, guest)
        #expect(guest.requests[1].payload == small)
        #expect(model.edgesLink.held == small && model.guestAreaKind == .whole)
        runtime.end()
    }

    /// A smaller shape that what is held covers, and readings of the same display that disagree, keep what is held and
    /// the whole screen: the scene needs nothing more, and the last settled need stands for the display while it settles.
    @Test func aSmallerShapeAndAnUnsettledReadingOfTheSameDisplayKeepWhatIsHeldAndTheWholeScreen() async throws {
        let guest = FakeShell()
        let model = model(screen: island(strip: 34))
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let big = try #require(model.edgesNeed).payload
        model.screen = island(strip: 24)
        #expect(await until { timers.pending.count == 1 })
        model.screen = unsettledIsland(strip: 24)
        #expect(model.edgesNeed == nil && model.needForArea?.payload == big)
        await settled(model, guest)
        #expect(model.edgesLink.held == big && model.guestAreaKind == .whole && guest.requests.count == 1)
        runtime.end()
        timers.end()
    }

    /// A change and its undo in one turn: the look at the undo finds the change in the model, as it does for an exchange
    /// in flight, and the settle states the shape again, which raises the area on its answer.
    @Test func aChangeAndItsUndoInOneTurnAreSeenAtTheUndoAndTheShapeIsStatedAgain() async throws {
        let guest = FakeShell()
        let model = model(screen: island(strip: 24))
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let small = try #require(model.edgesNeed).payload
        model.screen = island(strip: 34)
        model.screen = island(strip: 24)
        #expect(await until({ model.edgesLink.held == nil }, for: .seconds(2)))
        #expect(model.guestAreaKind == .bottom && guest.requests.count == 1)
        #expect(await endSettle(timers) { guest.requests.count == 2 })
        await settled(model, guest)
        #expect(guest.requests[1].payload == small)
        #expect(model.edgesLink.held == small && model.guestAreaKind == .whole)
        runtime.end()
    }

    /// The phone opens to an inner display whose readings have not settled while a return rechecks the cover's shape,
    /// and closes again inside the settle: the cover's shape was held across a display it said nothing of.
    @Test func aShapeHeldAcrossAnUnsettledOtherDisplayIsNotRaisedAgainByTheRefold() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        let cover = try #require(model.edgesNeed).payload
        #expect(model.guestAreaKind == .whole)
        let gate = Gate()
        guest.behaviour = .parked(gate)
        runtime.foreground()
        #expect(await until { guest.requests.count == 2 })
        // The inner display, its readings not yet agreeing: no shape is needed, and none is known for it.
        var unsettled = ScreenFixtures.inner()
        unsettled.cornersWindow = nil
        model.fold = unsettled.fold
        model.screen = unsettled
        #expect(model.edgesNeed == nil && model.needForArea == nil)
        #expect(await until { model.edgesLink.again && timers.pending.count == 1 }, "overtaken while the settle waits")
        #expect(await until({ model.edgesLink.held == nil }, for: .seconds(2)), "the cover's shape says nothing of it")
        gate.open()
        #expect(await until { guest.answered == 2 && model.edgesLink.sending == nil })
        #expect(model.edgesLink.held == nil && guest.requests.count == 2)
        // The phone closes inside the settle.
        fold(model, open: false)
        #expect(model.guestAreaKind != .whole, "not raised over a shape that may have been lost")
        #expect(await endSettle(timers) { guest.requests.count == 3 })
        await settled(model, guest)
        #expect(guest.requests[2].payload == cover)
        #expect(model.edgesLink.held == cover && model.guestAreaKind == .whole)
        runtime.end()
    }

    /// The notice of a boot that failed was dismissed, and Android restarted in place: the first exchange of the
    /// new boot is refused for the cover as the phone opens. The refusal is no failure of the inner display, so
    /// no notice follows, which the dismissal of the boot before would not have hidden.
    @Test func aRefusalOfTheFirstExchangeOfARestartedBootRaisesNoNoticeWhenThePhoneOpenedUnderIt() async throws {
        let guest = FakeShell()
        guest.behaviour = .notWritten
        let model = model(screen: ScreenFixtures.cover(), area: .whole)
        let (runtime, timers) = runtimeWithHeldSettle(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesNoticeShowing })
        model.dismissEdgesNotice()
        #expect(!model.edgesNoticeShowing)
        let gate = Gate()
        guest.behaviour = .parkedRefusal(gate)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { guest.requests.count == 2 })
        gate.open()
        fold(model, open: true)
        #expect(await until { guest.answered == 2 && model.edgesLink.sending == nil })
        #expect(model.edgesLink.outcome != .failed && !model.edgesNoticeShowing, "no notice for the cover's refusal")
        #expect(guest.requests.count == 2 && timers.pending.count == 1, "the settle states the shape")
        // The wait that is pending began with the restart, and the fold came inside it: it ends without quiet, and
        // the one that follows ends the settle.
        timers.end()
        #expect(await until { timers.pending.count == 1 })
        #expect(guest.requests.count == 2, "nothing is sent before the quiet interval ends")
        timers.end()
        #expect(await until { guest.requests.count == 3 })
        await settled(model, guest)
        let third = try #require(guest.requests.last)
        #expect(third.payload == model.edgesNeed?.payload && third.payload != guest.requests[1].payload)
        #expect(model.edgesLink.outcome == .told && !model.edgesNoticeShowing)
        runtime.end()
    }

    // MARK: The key bar's room

    /// VoiceOver first runs in a run that began without it: the bar's room is taken from Android's screen.
    private func voiceOverStarts(_ model: AppModel) {
        model.voiceOverRunning = { true }
        model.followVoiceOver()
    }

    @Test func theBarsFirstRoomUnderTheWholeScreenIsOneMoreExchangeAndOneSizeWhenItIsTold() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island(), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told && model.guestArea != nil })
        await settled(model, guest)
        #expect(guest.requests.count == 1)
        let before = try #require(model.guestArea)
        // VoiceOver starts: what Android holds covers what the bar's screen needs, yet the payload changed, so it
        // is told again, and the guest's screen shrinks once by the bar's room, staying the whole screen.
        voiceOverStarts(model)
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        #expect(guest.requests.count == 2, "the shape with the bar is told once")
        #expect(guest.requests[1].payload != guest.requests[0].payload)
        #expect(guest.requests[1].payload == model.edgesNeed?.payload)
        #expect(model.edgesLink.outcome == .told && !model.edgesNoticeShowing)
        #expect(model.guestAreaKind == .whole)
        let after = try #require(model.guestArea)
        #expect(after.height < before.height && after.minY == before.minY)
        runtime.end()
    }

    @Test func theBarsFirstRoomUnderTheWholeScreenIsASecondSizeWhenTheHelperFails() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island(), area: .whole)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told && model.guestArea != nil })
        await settled(model, guest)
        let before = try #require(model.guestArea)
        // The exchange for the bar's screen is not written: the documented fallback keeps Android clear of the
        // housing and the strip, a third size in all (whole, whole less the bar, and the safe area less the bar).
        guest.behaviour = .notWritten
        voiceOverStarts(model)
        #expect(await until { model.edgesLink.outcome == .failed })
        await settled(model, guest)
        #expect(guest.requests.count == 2, "nothing more is sent in the boot")
        #expect(model.guestAreaKind == .safe && model.edgesNoticeShowing)
        let fallback = try #require(model.guestArea)
        #expect(fallback.height < before.height && fallback.minY > before.minY, "the top inset returns")
        runtime.end()
    }

    @Test func underExtendToBottomTheBarsShapeIsToldToo() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island(), area: .bottom)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told && model.guestArea != nil })
        await settled(model, guest)
        #expect(guest.requests.count == 1)
        voiceOverStarts(model)
        #expect(await until { guest.requests.count == 2 })
        await settled(model, guest)
        #expect(guest.requests.count == 2 && guest.requests[1].payload != guest.requests[0].payload)
        #expect(model.edgesLink.outcome == .told && model.guestAreaKind == .bottom && !model.edgesNoticeShowing)
        runtime.end()
    }

    @Test func underTheSafeAreaTheBarsRoomIsTheOnlyChangeAndNothingIsTold() async throws {
        let guest = FakeShell()
        let model = model(screen: ScreenFixtures.island(), area: .safeArea)
        let runtime = runtime(for: model, guest: guest)
        runtime.begin()
        runtime.androidIsUp()
        #expect(await until { model.edgesLink.outcome == .told })
        await settled(model, guest)
        #expect(guest.requests.count == 1 && guest.requests[0].payload == .off)
        voiceOverStarts(model)
        await settled(model, guest)
        #expect(guest.requests.count == 1, "an area that states no shape has nothing to tell again")
        #expect(model.sizeLessKeyBar(CGSize(width: 402, height: 800)).height == 800 - KeyBar.room(pad: false))
        runtime.end()
    }
}
