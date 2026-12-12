// SPDX-License-Identifier: GPL-2.0-or-later

#if FEEDBACK_MAIL

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The installation method picker of the Send feedback sheet, hosted in the
/// application: it is in the sheet as the person meets it, starts on "Not
/// chosen" and never stands between them and Send, names the tool in the mail
/// and is offered again to the next sheet. The stored choice is a defaults
/// database of each test's own. They run where Send feedback is compiled in
/// (`FEEDBACK_ADDRESS` on the xcodebuild command line).
@Suite(.serialized)
@MainActor
struct SendFeedbackInstallMethodScreenTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 41_000_000_000
    )

    @MainActor private final class Composer {
        var request: SendFeedbackMailRequest?
        func open(_ request: SendFeedbackMailRequest, _ finish: @escaping @MainActor (SendFeedbackMailResult) -> Void) {
            self.request = request
        }
    }

    private struct Fixture {
        let app: AppModel
        let composer: Composer
        let defaults: UserDefaults
        let suite: String
        let root: URL

        func sheet() -> SendFeedbackModel { SendFeedbackModel(app: app, staging: SendFeedbackStaging(root: root)) }

        var stored: String? { defaults.string(forKey: SendFeedbackInstallPreference.key) }

        func tearDown() {
            defaults.removePersistentDomain(forName: suite)
            try? FileManager.default.removeItem(at: root)
        }
    }

    private func fixture() -> Fixture {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KB pages", appVersion: "1.0 (9)")
        let app = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        app.driver = StubDriver(plan: .normal)
        app.phase = .running(.normal)
        let composer = Composer()
        let suite = "andarium.test.installMethodScreen.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        var services = SendFeedbackServices()
        services.address = { "feedback@example.com" }
        services.canSendMail = { true }
        services.presentMail = { request, finish in
            composer.open(request, finish)
            return true
        }
        services.captureScreen = { _ in nil }
        services.runningSeconds = { _ in 125 }
        services.installPreference = SendFeedbackInstallPreference(defaults: defaults)
        app.feedbackServices = services
        let root = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-feedback-install-\(UUID().uuidString)", isDirectory: true)
        return Fixture(app: app, composer: composer, defaults: defaults, suite: suite, root: root)
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(10))
        }
        return condition()
    }

    private func nodes(in node: NSObject) -> [NSObject] { ScreenTree.nodes(in: node) }

    // MARK: In the mail

    @Test func sendWorksWithNothingChosenAndTheBlockSaysNotStated() throws {
        let fixture = fixture()
        defer { fixture.tearDown() }
        let sheet = fixture.sheet()
        #expect(sheet.installMethod == nil, "the picker starts on Not chosen")
        sheet.form.problem = "It stops"
        sheet.form.details = "Every time."
        #expect(sheet.state.canSend, "nothing chosen blocks nothing")
        sheet.sendAnyway()
        let request = try #require(fixture.composer.request)
        #expect(request.body.contains("\n--\nApp: Andarium "))
        #expect(request.body.contains("\nInstalled with: not stated\n"))
        #expect(fixture.stored == nil, "no choice, nothing kept")
        sheet.close()
    }

    @Test(arguments: SendFeedbackInstallMethod.allCases)
    func eachToolChosenIsNamedInTheMailAndInTheBlockTheSheetShows(_ method: SendFeedbackInstallMethod) throws {
        let fixture = fixture()
        defer { fixture.tearDown() }
        let sheet = fixture.sheet()
        sheet.chooseInstallMethod(method)
        #expect(sheet.installMethod == method)
        #expect(sheet.information.lines[1] == "Installed with: \(method.name)", "the block the sheet shows says it")
        sheet.form.problem = "It stops"
        sheet.form.details = "Every time."
        sheet.sendAnyway()
        let request = try #require(fixture.composer.request)
        #expect(request.body.contains("\nInstalled with: \(method.name)\n"))
        #expect(!request.body.contains("not stated"))
        sheet.close()
    }

    // MARK: A build that states its source

    @Test func aDebugBuildStatesNoSourceAndAsksThePerson() {
        let fixture = fixture()
        defer { fixture.tearDown() }
        #expect(SendFeedbackConfiguration.installChannel == nil, "only the AltStore configuration states one")
        #expect(fixture.app.feedbackServices.installChannel == nil)
        let sheet = fixture.sheet()
        #expect(sheet.offersInstallChoice)
        sheet.close()
    }

    @Test func aBuildThatStatesItsSourceSaysItWhateverAnotherBuildKeptAndTakesNoChoice() throws {
        let fixture = fixture()
        defer { fixture.tearDown() }
        SendFeedbackInstallPreference(defaults: fixture.defaults).keep(.sideStore)
        fixture.app.feedbackServices.installChannel = SendFeedbackInstallChannel.altStorePAL
        let sheet = fixture.sheet()
        #expect(!sheet.offersInstallChoice)
        #expect(sheet.installMethod == nil, "the stored tool is not read")
        #expect(sheet.information.lines[1] == "Installed with: AltStore PAL")
        sheet.chooseInstallMethod(.feather)
        #expect(sheet.installMethod == nil && fixture.stored == "sideStore", "a choice changes nothing and is not kept")
        sheet.form.problem = "It stops"
        sheet.form.details = "Every time."
        sheet.sendAnyway()
        let request = try #require(fixture.composer.request)
        #expect(request.body.contains("\nInstalled with: AltStore PAL\n"))
        #expect(!request.body.contains("SideStore") && !request.body.contains("Feather") && !request.body.contains("not stated"))
        sheet.close()
    }

    @Test func theSheetOfABuildThatStatesItsSourceHasNoPicker() async throws {
        let fixture = fixture()
        defer { fixture.tearDown() }
        fixture.app.feedbackServices.installChannel = SendFeedbackInstallChannel.altStorePAL
        let lease = try await HostWindow.take()
        defer { lease.give() }
        var shown: SendFeedbackModel?
        let controller = hostSheet(fixture, in: lease, prepare: { shown = $0 })
        // The fields below the picker's place are drawn: the sheet is whole, and has no row to say how it was installed.
        let drawn = await eventually {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            let words = nodes(in: controller.view).compactMap(\.accessibilityLabel)
            return shown != nil && words.contains("What went wrong?") && words.contains("What did you do, and what happened?")
        }
        try #require(drawn, "the sheet was not drawn; is ApplicationAccessibilityEnabled on?")
        let words = nodes(in: controller.view).compactMap(\.accessibilityLabel)
        #expect(!words.contains("Installed with"), "\(words)")
        shown?.close()
    }

    // MARK: Remembered

    @Test func theLastChoiceIsOfferedAgainByTheNextSheetAndNotChosenForgetsIt() {
        let fixture = fixture()
        defer { fixture.tearDown() }
        let first = fixture.sheet()
        first.chooseInstallMethod(.liveContainer)
        #expect(fixture.stored == "liveContainer")
        first.chooseInstallMethod(.feather)
        first.close()
        let second = fixture.sheet()
        #expect(second.installMethod == .feather, "the last choice, offered again")
        #expect(!second.state.hasContent, "an offered choice is no draft: the sheet still closes without asking")
        #expect(second.information.lines[1] == "Installed with: Feather")
        second.chooseInstallMethod(nil)
        #expect(fixture.stored == nil, "Not chosen forgets it")
        second.close()
        let third = fixture.sheet()
        #expect(third.installMethod == nil)
        third.close()
    }

    @Test func aStoredValueOfNoToolOpensTheSheetOnNotChosen() throws {
        let fixture = fixture()
        defer { fixture.tearDown() }
        fixture.defaults.set("aToolOfAnEarlierRelease", forKey: SendFeedbackInstallPreference.key)
        let sheet = fixture.sheet()
        #expect(sheet.installMethod == nil, "a value that names no tool is not a choice")
        #expect(sheet.information.lines[1] == "Installed with: not stated")
        sheet.form.problem = "It stops"
        sheet.form.details = "Every time."
        sheet.sendAnyway()
        let request = try #require(fixture.composer.request)
        #expect(request.body.contains("\nInstalled with: not stated\n"))
        sheet.close()
    }

    @Test func aChoiceMadeAfterTheSheetClosedOrTheMailWasSentChangesNothing() throws {
        let fixture = fixture()
        defer { fixture.tearDown() }
        let sheet = fixture.sheet()
        sheet.chooseInstallMethod(.altStore)
        sheet.form.problem = "It stops"
        sheet.form.details = "Every time."
        sheet.sendAnyway()
        sheet.mailFinished(.sent)
        sheet.chooseInstallMethod(.feather)
        #expect(sheet.installMethod == .altStore && fixture.stored == "altStore", "the sent mail keeps its block")
        sheet.close()
        sheet.chooseInstallMethod(.sideloadly)
        #expect(fixture.stored == "altStore")
    }

    @Test func theChoiceIsNotAskedOfTheBugReportOrWrittenAnywhereButTheMailAndTheDefaults() throws {
        let fixture = fixture()
        defer { fixture.tearDown() }
        let sheet = fixture.sheet()
        sheet.chooseInstallMethod(.plumeImpactor)
        // The application's own information is untouched.
        #expect(fixture.app.feedbackInformation().installMethod == nil)
        #expect(fixture.defaults.dictionaryRepresentation().filter { $0.key.hasPrefix("andarium.") }.count == 1)
        sheet.close()
    }

    // MARK: The sheet as it is drawn

    private func hostSheet(
        _ fixture: Fixture, in lease: HostWindow.Lease, prepare: @escaping @MainActor (SendFeedbackModel) async -> Void = { _ in }
    ) -> UIHostingController<some View> {
        fixture.app.feedbackServices.previewPrepare = prepare
        let controller = UIHostingController(
            rootView: SendFeedbackSheet(app: fixture.app).environment(fixture.app).frame(width: 390, height: 844))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        return controller
    }

    @Test func thePickerIsInTheSheetNearTheTopFieldsAndReadsItsLabelValueAndHint() async throws {
        let fixture = fixture()
        defer { fixture.tearDown() }
        let lease = try await HostWindow.take()
        defer { lease.give() }
        var shown: SendFeedbackModel?
        let controller = hostSheet(fixture, in: lease, prepare: { shown = $0 })
        var picker: NSObject?
        let drawn = await eventually {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            picker = nodes(in: controller.view).first { $0.accessibilityLabel == "Installed with" }
            return picker != nil && shown != nil
        }
        try #require(drawn, "the picker was not drawn; is ApplicationAccessibilityEnabled on?")
        let found = try #require(picker)
        #expect(found.accessibilityValue == "Not chosen", "it starts on the neutral row: \(String(describing: found.accessibilityValue))")
        #expect(found.accessibilityHint == "Optional. Choose the tool you installed Andarium with.")
        #expect(found.accessibilityTraits.contains(.button))
        // Near the top fields: after the Problem line, before the Details (read by their prompts).
        let words = nodes(in: controller.view).compactMap(\.accessibilityLabel)
        let problem = words.firstIndex(of: "What went wrong?"), picked = words.firstIndex(of: "Installed with")
        let details = words.firstIndex(of: "What did you do, and what happened?")
        #expect(problem != nil && picked != nil && details != nil && problem! < picked! && picked! < details!, "\(words)")
        shown?.chooseInstallMethod(.sideStore)
        let said = await eventually {
            controller.view.layoutIfNeeded()
            return nodes(in: controller.view).first { $0.accessibilityLabel == "Installed with" }?.accessibilityValue == "SideStore"
        }
        #expect(said, "a choice reads as the tool's own name")
        shown?.chooseInstallMethod(.other)
        let other = await eventually {
            controller.view.layoutIfNeeded()
            return nodes(in: controller.view).first { $0.accessibilityLabel == "Installed with" }?.accessibilityValue == "Other"
        }
        #expect(other)
        shown?.close()
    }

    @Test func theSheetOpensOnTheRememberedToolAndSendNeedsNoChoice() async throws {
        let fixture = fixture()
        defer { fixture.tearDown() }
        SendFeedbackInstallPreference(defaults: fixture.defaults).keep(.feather)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        var shown: SendFeedbackModel?
        let controller = hostSheet(fixture, in: lease, prepare: { shown = $0 })
        // The sheet hands its model over from a task of its own, which can run after the first drawing.
        let drawn = await eventually {
            controller.view.layoutIfNeeded()
            return shown != nil
                && nodes(in: controller.view).first { $0.accessibilityLabel == "Installed with" }?.accessibilityValue == "Feather"
        }
        try #require(drawn, "the remembered tool is the sheet's first")
        #expect(shown?.installMethod == .feather)
        shown?.close()
    }
}

#endif
