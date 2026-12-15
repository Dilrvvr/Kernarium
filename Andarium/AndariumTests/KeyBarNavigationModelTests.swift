// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// Android's navigation under the key bar, as the model plays it against a stand-in guest
/// shell: gesture navigation is chosen once when the bar first shows in a run, with the
/// person's own choice stored on the guest first; a start with no bar takes the choice back; a
/// run's later turns of VoiceOver change nothing; and nothing is asked of Recovery or of a
/// guest that is not up. `KeyBarNavigationTests` (core) proves the control itself.
@MainActor
struct KeyBarNavigationModelTests {
    private static let navbar = "com.android.internal.systemui.navbar."

    private actor Android: GuestShell {
        var enabled: String?
        private(set) var changes: [String] = []
        private(set) var answers = true

        init(enabled: String? = nil) { self.enabled = enabled.map { KeyBarNavigationModelTests.navbar + $0 } }

        func setAnswers(_ value: Bool) { answers = value }

        func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
            guard answers else { throw CancellationError() }
            if command == KeyBarNavigation.readCommand {
                let text = ["threebutton", "twobutton", "gestural"].map { name in
                    let package = KeyBarNavigationModelTests.navbar + name
                    return "[\(enabled == package ? "x" : " ")] " + package
                }.joined(separator: "\n")
                return GuestShellOutput(text: "android\n" + text + "\n", exitCode: 0)
            }
            changes.append(command)
            if command.hasPrefix("cmd overlay enable-exclusive --category ") {
                enabled = String(command.dropFirst("cmd overlay enable-exclusive --category ".count))
            } else if command.hasPrefix("cmd overlay disable ") {
                if enabled == String(command.dropFirst("cmd overlay disable ".count)) { enabled = nil }
            }
            return GuestShellOutput(text: "", exitCode: 0)
        }
    }

    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
        freeStorageBytes: 40_000_000_000)

    private func model(android: Android, voiceOver: Bool, record: KeyBarNavigation.Record? = nil)
        -> (AppModel, StubDriver, VoiceOverSwitch)
    {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KB pages", appVersion: "1")
        var guest = Guest.fresh(on: host)
        guest.keyBarNavigation = record
        let model = AppModel(
            guest: guest, host: host, system: system, capabilities: .device, createRequirementBytes: 1)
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

    @Test func aRunThatBeginsWithVoiceOverChoosesGesturesAndStoresTheDefaultFirst() async {
        let android = Android()
        let (model, driver, _) = model(android: android, voiceOver: true)
        begin(model)
        #expect(await settles { await android.enabled == Self.navbar + "gestural" })
        #expect(model.guest?.keyBarNavigation == KeyBarNavigation.Record(previous: nil))
        // The record was written to the guest's file before Android changed.
        #expect(driver.savedGuest?.keyBarNavigation == KeyBarNavigation.Record(previous: nil))
        #expect(await android.changes == [KeyBarNavigation.enterCommand])
    }

    @Test func voiceOverTurningOnLaterInTheRunChoosesGesturesOnceAndNothingMovesAfter() async {
        let android = Android(enabled: "twobutton")
        let (model, _, voiceOver) = model(android: android, voiceOver: false)
        begin(model)
        // Nothing recorded, nothing taken back, nothing changed.
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.changes.isEmpty)
        voiceOver.on = true
        model.followVoiceOver()
        #expect(await settles { await android.enabled == Self.navbar + "gestural" })
        #expect(model.guest?.keyBarNavigation == KeyBarNavigation.Record(previous: Self.navbar + "twobutton"))
        // VoiceOver goes off and on again: the run keeps its bar and does not touch Android.
        for on in [false, true, false] {
            voiceOver.on = on
            model.followVoiceOver()
        }
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.changes == [KeyBarNavigation.enterCommand])
    }

    @Test func aStartWithoutABarTakesTheChoiceBackAndForgetsTheRecord() async {
        // The last run ended with its bar up: Android stayed on gestures and the guest kept the record.
        let android = Android(enabled: "gestural")
        let record = KeyBarNavigation.Record(previous: Self.navbar + "threebutton")
        let (model, driver, _) = model(android: android, voiceOver: false, record: record)
        begin(model)
        #expect(await settles { await android.enabled == Self.navbar + "threebutton" })
        #expect(await settles { model.guest?.keyBarNavigation == nil })
        #expect(driver.savedGuest?.keyBarNavigation == nil)
    }

    @Test func aStartWithABarKeepsGesturesAndTheRecordAndChangesNothing() async {
        let android = Android(enabled: "gestural")
        let record = KeyBarNavigation.Record(previous: Self.navbar + "threebutton")
        let (model, _, _) = model(android: android, voiceOver: true, record: record)
        begin(model)
        try? await Task.sleep(for: .milliseconds(150))
        #expect(await android.changes.isEmpty)
        #expect(model.guest?.keyBarNavigation == record)
    }

    @Test func aGuestThatDoesNotAnswerIsTriedAgainAndChangesNothingUntilItDoes() async {
        let android = Android()
        await android.setAnswers(false)
        let (model, _, _) = model(android: android, voiceOver: true)
        model.keyBarNavigationRetry = .milliseconds(300)
        begin(model)
        try? await Task.sleep(for: .milliseconds(30))
        #expect(await android.enabled == nil)
        #expect(model.guest?.keyBarNavigation == nil)
        await android.setAnswers(true)
        #expect(await settles { await android.enabled == Self.navbar + "gestural" })
        #expect(model.guest?.keyBarNavigation == KeyBarNavigation.Record(previous: nil))
    }

    @Test func aGuestThatWillNotKeepTheRecordIsNotChanged() async {
        let android = Android()
        let (model, driver, _) = model(android: android, voiceOver: true)
        driver.saveError = CocoaError(.fileWriteOutOfSpace)
        begin(model)
        try? await Task.sleep(for: .milliseconds(150))
        #expect(await android.changes.isEmpty)
        #expect(await android.enabled == nil)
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
        #expect(await android.changes.isEmpty)
        #expect(model.guest?.keyBarNavigation == nil)
    }

    @Test func aFoldedDisplayKeepsItsOwnKeysAndAndroidsNavigation() async {
        let android = Android()
        let (model, _, _) = model(android: android, voiceOver: true)
        model.fold = FoldSessionHostingTests.Pose.uprightFlat.reading
        begin(model)
        try? await Task.sleep(for: .milliseconds(100))
        #expect(await android.changes.isEmpty)
    }
}
