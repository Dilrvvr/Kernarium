// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// Android's navigation under the key bar, as the model plays it against a stand-in guest shell:
/// when the bar first shows in a virtual machine one exchange switches Android to gesture
/// navigation and leaves it there; the model stores nothing and takes nothing back; a run's
/// later turns of VoiceOver change nothing; and nothing is asked of Recovery or of a guest that
/// is not up. `KeyBarNavigationTests` (core) proves the exchange itself against a shell.
@MainActor
struct KeyBarNavigationModelTests {
    private static let navbar = "com.android.internal.systemui.navbar."

    /// What the exchange does in Android, as its settings are kept: the setting says it was done.
    private actor Android: GuestShell {
        var enabled: String?
        var setting: String?
        private(set) var attempts = 0
        private(set) var switches = 0
        /// How many answers are lost on the way back, after what they did was done.
        var lostReplies = 0
        var answers = true

        init(enabled: String? = nil, setting: String? = nil) {
            self.enabled = enabled.map { KeyBarNavigationModelTests.navbar + $0 }
            self.setting = setting
        }

        func set(answers: Bool) { self.answers = answers }
        func set(lostReplies: Int) { self.lostReplies = lostReplies }
        /// The person picks a navigation in Android's own Settings.
        func person(chooses name: String) { enabled = KeyBarNavigationModelTests.navbar + name }

        func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
            attempts += 1
            guard answers else { throw CancellationError() }
            guard command == KeyBarNavigation.command else { return GuestShellOutput(text: "", exitCode: 0) }
            if setting != "1" {
                let gestures = enabled?.hasPrefix(KeyBarNavigationModelTests.navbar + "gestural") ?? false
                if !gestures {
                    enabled = KeyBarNavigationModelTests.navbar + "gestural"
                    switches += 1
                }
                setting = "1"
            }
            if lostReplies > 0 {
                lostReplies -= 1
                throw CancellationError()
            }
            return GuestShellOutput(text: (setting ?? "null") + "\n", exitCode: 0)
        }
    }

    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
        freeStorageBytes: 40_000_000_000)

    private func model(android: Android, voiceOver: Bool) -> (AppModel, StubDriver, VoiceOverSwitch) {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KB pages", appVersion: "1")
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device,
            createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.guestShellStandIn = android
        model.keyBarNavigationRetry = .milliseconds(5)
        let reading = VoiceOverSwitch(voiceOver)
        model.voiceOverRunning = { reading.on }
        return (model, driver, reading)
    }

    final class VoiceOverSwitch {
        var on: Bool
        init(_ on: Bool) { self.on = on }
    }

    /// A run begins: booting, then up.
    private func begin(_ model: AppModel) {
        model.phase = .booting(.normal)
        model.followVoiceOver()
        model.followRunForKeyBar()
        model.phase = .running(.normal)
        model.followRunForKeyBar()
    }

    private func settles(_ condition: @escaping @MainActor () async -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline {
            if await condition() { return true }
            try? await Task.sleep(for: .milliseconds(10))
        }
        return await condition()
    }

    @Test func aRunThatBeginsWithVoiceOverSwitchesToGesturesOnceAndStoresNothing() async {
        let android = Android()
        let (model, driver, _) = model(android: android, voiceOver: true)
        let guest = model.guest
        begin(model)
        #expect(await settles { await android.setting == "1" })
        #expect(await android.enabled == Self.navbar + "gestural")
        #expect(await android.attempts == 1)
        // Nothing of it is on the host: the guest is as it was and nothing was saved.
        #expect(model.guest == guest)
        #expect(driver.savedGuest == nil)
    }

    @Test func voiceOverTurningOnLaterInTheRunSwitchesOnceAndNothingMovesAfter() async {
        let android = Android(enabled: "twobutton")
        let (model, _, voiceOver) = model(android: android, voiceOver: false)
        begin(model)
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.attempts == 0)
        voiceOver.on = true
        model.followVoiceOver()
        #expect(await settles { await android.enabled == Self.navbar + "gestural" })
        // VoiceOver goes off and on again: the run keeps its bar and does not ask Android again.
        for on in [false, true, false] {
            voiceOver.on = on
            model.followVoiceOver()
        }
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.attempts == 1)
    }

    @Test func aPersonsLaterChoiceOfButtonsIsKeptThroughTheRunAndAnAndroidRestart() async {
        let android = Android(enabled: "threebutton")
        let (model, _, voiceOver) = model(android: android, voiceOver: true)
        begin(model)
        #expect(await settles { await android.setting == "1" })
        // The person picks the buttons again in Android's settings; VoiceOver goes off and on.
        await android.person(chooses: "threebutton")
        for on in [false, true] {
            voiceOver.on = on
            model.followVoiceOver()
        }
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.enabled == Self.navbar + "threebutton")
        #expect(await android.attempts == 1)
        // Android restarts inside the run: it is asked once more, and finds the setting there.
        model.restart()
        model.phase = .booting(.normal)
        model.followRunForKeyBar()
        model.phase = .running(.normal)
        model.followRunForKeyBar()
        #expect(await settles { await android.attempts == 2 })
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.enabled == Self.navbar + "threebutton")
        #expect(await android.switches == 1)
    }

    @Test func aReplyThatIsLostIsMetByAskingAgainAndNothingIsChangedTwice() async {
        let android = Android(enabled: "threebutton")
        await android.set(lostReplies: 2)
        let (model, _, _) = model(android: android, voiceOver: true)
        begin(model)
        #expect(await settles { await android.attempts == 3 })
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.attempts == 3)
        #expect(await android.switches == 1)
        #expect(await android.setting == "1")
    }

    @Test func aGuestThatDoesNotAnswerIsTriedAFewTimesThenAtTheNextTurnOfVoiceOver() async {
        let android = Android()
        await android.set(answers: false)
        let (model, _, voiceOver) = model(android: android, voiceOver: true)
        begin(model)
        #expect(await settles { await android.attempts == AppModel.keyBarNavigationAttempts })
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.attempts == AppModel.keyBarNavigationAttempts)
        #expect(await android.enabled == nil)
        // It answers now; the next turn of VoiceOver asks again and the switch is made.
        await android.set(answers: true)
        voiceOver.on = false
        model.followVoiceOver()
        voiceOver.on = true
        model.followVoiceOver()
        #expect(await settles { await android.setting == "1" })
        #expect(await android.enabled == Self.navbar + "gestural")
    }

    @Test func recoveryAndTheBootAndHomeAskNothingOfAndroid() async {
        let android = Android()
        let (model, _, _) = model(android: android, voiceOver: true)
        model.phase = .booting(.normal)
        model.followVoiceOver()
        model.followRunForKeyBar()
        model.phase = .home
        model.followRunForKeyBar()
        model.phase = .booting(.recovery)
        model.followRunForKeyBar()
        model.phase = .running(.recovery)
        model.followRunForKeyBar()
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.attempts == 0)
    }

    @Test func aFoldedDisplayKeepsItsOwnKeysAndAndroidsNavigation() async {
        let android = Android()
        let (model, _, _) = model(android: android, voiceOver: true)
        model.fold = FoldSessionHostingTests.Pose.uprightFlat.reading
        begin(model)
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.attempts == 0)
    }

    // MARK: What the run keeps

    @Test func androidsRestartKeepsTheBarsSpaceAndTheBar() {
        let (model, _, voiceOver) = model(android: Android(), voiceOver: true)
        begin(model)
        #expect(model.keyBarGivesRoom && model.keyBarShown)
        // VoiceOver is off by the time Android restarts, as when a person turns it off to use
        // Android's own reader: the guest boots again at the size it had, with the bar.
        voiceOver.on = false
        model.followVoiceOver()
        model.restart()
        model.phase = .booting(.normal)
        model.followRunForKeyBar()
        #expect(model.keyBarGivesRoom)
        model.phase = .running(.normal)
        model.followRunForKeyBar()
        #expect(model.keyBarShown && model.session.keyBarShowing)
    }

    @Test func aRunThatEndsLetsTheSpaceGo() {
        let (model, _, voiceOver) = model(android: Android(), voiceOver: true)
        begin(model)
        voiceOver.on = false
        model.followVoiceOver()
        #expect(model.keyBarGivesRoom)
        model.phase = .home
        model.followRunForKeyBar()
        #expect(!model.keyBarGivesRoom)
    }

    // MARK: What VoiceOver is told when the bar appears

    private final class Said {
        var lines: [String] = []
        var queued: [Bool] = []
        var high: [Bool] = []
    }

    @Test func theBarAppearingInARunningSessionIsToldOnceAsTheRunsStartSentenceIs() {
        let (model, _, voiceOver) = model(android: Android(), voiceOver: false)
        begin(model)
        let said = Said()
        model.announcer = { text, queued, high in
            said.lines.append(text)
            said.queued.append(queued)
            said.high.append(high)
        }
        let spoken = Said()
        model.runStartAnnouncer = { text, _ in spoken.lines.append(text) }
        #expect(said.lines.isEmpty && spoken.lines.isEmpty)
        voiceOver.on = true
        model.followVoiceOver()
        // By the announcer of the run's start sentence (high priority, held against what would cut it), once.
        #expect(spoken.lines == [RootView.spoken(.running(.normal), keyBar: true) ?? ""])
        #expect(said.lines.isEmpty)
        // The bar stays: VoiceOver off and on again, and the phase's own turns, say nothing more.
        for on in [false, true, false, true] {
            voiceOver.on = on
            model.followVoiceOver()
        }
        model.followRunForKeyBar()
        #expect(spoken.lines.count == 1)
        #expect(said.lines.isEmpty)
    }

    @Test func aRunThatBeginsWithTheBarSaysNothingOfAppearing() {
        // The run's own start sentence says where the keys are (`announceRunStart`).
        let (model, _, _) = model(android: Android(), voiceOver: true)
        let said = Said()
        model.announcer = { text, queued, _ in
            said.lines.append(text)
            said.queued.append(queued)
        }
        model.phase = .booting(.normal)
        model.followVoiceOver()
        model.followRunForKeyBar()
        model.phase = .running(.normal)
        model.followVoiceOver()
        model.followRunForKeyBar()
        #expect(said.lines.isEmpty)
    }

    @Test func aFoldedDisplayIsToldNothingOfABar() {
        let (model, _, voiceOver) = model(android: Android(), voiceOver: false)
        model.fold = FoldSessionHostingTests.Pose.uprightFlat.reading
        begin(model)
        let said = Said()
        model.announcer = { text, _, _ in said.lines.append(text) }
        voiceOver.on = true
        model.followVoiceOver()
        #expect(said.lines.isEmpty)
    }
}
