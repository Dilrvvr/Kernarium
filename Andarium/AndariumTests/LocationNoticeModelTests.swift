// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Holds the location notice's waits until a test ends them, and gives the
/// model the clock a test moves by hand.
@MainActor
final class LocationNoticePace {
    private(set) var waits: [Duration] = []
    private var held: CheckedContinuation<Void, Never>?
    var now = ContinuousClock.now
    private(set) var told: [String] = []
    /// Whether each of those was said at high priority.
    private(set) var toldHigh: [Bool] = []

    func attach(to model: AppModel) {
        model.locationNoticeSleep = { [self] duration in await sleep(duration) }
        model.locationNoticeClock = { [self] in now }
        model.announcer = { [self] text, _, high in
            told.append(text)
            toldHigh.append(high)
        }
    }

    private func sleep(_ duration: Duration) async {
        waits.append(duration)
        await withTaskCancellationHandler {
            await withCheckedContinuation { held = $0 }
        } onCancel: {
            Task { @MainActor in self.letGo() }
        }
    }

    var isWaiting: Bool { held != nil }

    func advance(_ seconds: Double) { now = now.advanced(by: .milliseconds(Int((seconds * 1000).rounded()))) }

    /// The wait ends `seconds` later by the model's clock.
    func release(after seconds: Double) {
        advance(seconds)
        letGo()
    }

    private func letGo() {
        let continuation = held
        held = nil
        continuation?.resume()
    }

    /// Lets the model's task run until `condition` holds, for at most five seconds.
    static func until(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(5)
        while !condition() {
            if ContinuousClock.now > deadline { return false }
            try? await Task.sleep(for: .milliseconds(1))
        }
        return true
    }
}

/// The notice over the session when Android asks for the location while
/// Location is off: when it comes and for what cause, that Turn On goes the
/// way of Home's switch (iOS's question included), that it comes once in a run
/// of Android, how long it stays, what VoiceOver is told, and what the bug
/// report says. iOS's permission is a fake; no real position is read.
@MainActor
struct LocationNoticeModelTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private struct Setup {
        let model: AppModel
        let access: FakeLocationAccess
        let pace: LocationNoticePace
        let driver: StubDriver
        let opened: Opened
    }

    @MainActor final class Opened { var settings = 0 }

    /// A normal session in front, with the location controller on a fake
    /// permission in `access` and the switch as `chosen` says.
    private func setup(_ access: LocationAuthorization = .notDetermined, chosen: Bool = false, running: Bool = true) -> Setup {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
        var guest = Guest.fresh(on: host)
        guest.location = chosen
        let model = AppModel(guest: guest, host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        let opened = Opened()
        model.openSettings = { opened.settings += 1 }
        let fake = FakeLocationAccess(access)
        model.location = LocationController(model: model, source: fake) {}
        let pace = LocationNoticePace()
        pace.attach(to: model)
        if running { model.phase = .running(.normal) }
        return Setup(model: model, access: fake, pace: pace, driver: driver, opened: opened)
    }

    // MARK: When it comes

    @Test func androidPoweringTheReceiverWhileLocationIsOffRaisesTheNoticeAndVoiceOverIsToldOnce() {
        let s = setup()
        #expect(s.model.locationBanner == nil, "nothing before Android asks")
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationBanner == .off)
        #expect(s.pace.told == [LocationNoticeWords.announcement(.off)])
        #expect(s.pace.told.first == "Location is off. Android asked for this device\u{2019}s location.")
        #expect(s.model.locationNotice.requests == 1)
    }

    @Test func noNoticeWhileLocationAnswersTheRequestButTheRequestIsCounted() {
        let s = setup(.precise, chosen: true)
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationBanner == nil)
        #expect(s.pace.told.isEmpty)
        #expect(s.model.locationNotice.requests == 1)
    }

    @Test func anApproximateLocationIsNoNotice() {
        let s = setup(.approximate, chosen: true)
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationBanner == nil, "Location is on and iOS gives an area: no notice for that")
        // With the switch off the way out is the switch, whatever the access.
        let off = setup(.approximate, chosen: false)
        off.model.locationReceiverChanged(true)
        #expect(off.model.locationBanner == .off)
    }

    @Test func iOSRefusingAndLocationServicesOffEachHaveTheirOwnNoticeWithOpenSettings() {
        for (access, cause) in [(LocationAuthorization.denied, LocationNoticeCause.notAllowed), (.servicesOff, .servicesOff)] {
            let s = setup(access)
            s.model.locationReceiverChanged(true)
            #expect(s.model.locationBanner == cause, "\(access)")
            #expect(s.pace.told == [LocationNoticeWords.announcement(cause)])
            s.model.openSettingsFromLocationNotice()
            #expect(s.opened.settings == 1, "\(access)")
            #expect(s.model.locationBanner == nil, "the notice has done its work")
            #expect(s.model.guest?.location == false, "nothing turns on by itself")
            #expect(s.model.locationAwaitsSettings, "the switch turns on when Andarium returns with access: \(access)")
        }
    }

    @Test func aRestrictedDeviceHasNoNoticeBecauseThePersonHasNothingToDo() {
        let s = setup(.restricted)
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationBanner == nil)
        #expect(s.model.locationNotice.requests == 1)
    }

    @Test func noSessionInFrontNoNoticeUntilThereIs() {
        let s = setup(running: false)
        s.model.phase = .home
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationBanner == nil, "no session")
        s.model.phase = .running(.normal)
        #expect(s.model.locationBanner == .off, "the run's one notice was not spent where nobody could see it")
        let away = setup()
        away.model.applicationActive = false
        away.model.locationReceiverChanged(true)
        #expect(away.model.locationBanner == nil, "Andarium is not in front")
        away.model.applicationActive = true
        #expect(away.model.locationBanner == .off)
        let recovery = setup(running: false)
        recovery.model.phase = .running(.recovery)
        recovery.model.locationReceiverChanged(true)
        #expect(recovery.model.locationBanner == nil, "recovery is no session of the person's")
    }

    // MARK: Turn On

    @Test func turnOnAsksIOSAsHomesSwitchDoesAndConfirmsAfterTheAnswer() async {
        let s = setup()
        s.model.locationReceiverChanged(true)
        s.model.turnOnLocationFromNotice()
        #expect(s.access.asked == 1, "the permission question of Home's switch")
        #expect(s.model.guest?.location == true)
        #expect(s.model.locationBanner == nil)
        #expect(!s.model.locationConfirmationShowing, "iOS's question is on the screen")
        #expect(s.pace.told == [LocationNoticeWords.announcement(.off)])
        s.access.answer(.precise)
        #expect(s.model.locationConfirmationShowing)
        #expect(s.pace.told.last == "Location is on. If the app is still searching, try again in the app.")
        // The notice came as Android asked; the confirmation comes as iOS's question closes, at the
        // priority the run's start sentence has, which VoiceOver's own speech does not cut off.
        #expect(s.pace.toldHigh == [false, true])
        #expect(s.model.locationShownOn)
        // Four seconds, and it goes.
        #expect(await LocationNoticePace.until { s.pace.isWaiting })
        #expect(s.pace.waits.last == .seconds(4))
        s.pace.release(after: 4)
        #expect(await LocationNoticePace.until { !s.model.locationConfirmationShowing })
    }

    @Test func aRefusalOfIOSsQuestionLeavesLocationOffAndConfirmsNothing() {
        let s = setup()
        s.model.locationReceiverChanged(true)
        s.model.turnOnLocationFromNotice()
        s.access.answer(.denied)
        #expect(!s.model.locationConfirmationShowing)
        #expect(s.model.guest?.location == false, "a refusal takes the choice back")
        #expect(s.model.locationBanner == nil, "the run's one notice is used")
        #expect(s.pace.told == [LocationNoticeWords.announcement(.off)])
    }

    @Test func turnOnWhereIOSAlreadyAllowsAsksNothingAndConfirmsAtOnce() {
        let s = setup(.precise, chosen: false)
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationBanner == .off)
        s.model.turnOnLocationFromNotice()
        #expect(s.access.asked == 0)
        #expect(s.model.guest?.location == true)
        #expect(s.model.locationShownOn)
        #expect(s.model.locationConfirmationShowing)
    }

    @Test func turnOnOfThePreviewWithNoPermissionControllerStillConfirms() {
        // The Simulator preview has no controller: iOS's answer is taken as given.
        let s = setup()
        s.model.location = nil
        s.model.locationReceiverChanged(true)
        s.model.turnOnLocationFromNotice()
        #expect(s.model.locationShownOn)
        #expect(s.model.locationConfirmationShowing)
    }

    @Test func notNowPutsTheNoticeAwayForTheRunAndTurnsNothingOn() {
        let s = setup()
        s.model.locationReceiverChanged(true)
        s.model.dismissLocationNotice()
        #expect(s.model.locationBanner == nil)
        #expect(s.model.guest?.location == false)
        #expect(s.access.asked == 0)
        #expect(!s.model.locationConfirmationShowing)
    }

    // MARK: Once per run, and for how long

    @Test func theNoticeStaysAtLeastEightSecondsGoesTwoSecondsAfterTheReceiverAndNeverComesBack() async {
        let s = setup()
        s.model.locationReceiverChanged(true)
        s.pace.advance(1)
        s.model.locationReceiverChanged(false)
        #expect(s.model.locationBanner == .off, "an app that asked once and gave up is still seen")
        #expect(await LocationNoticePace.until { s.pace.isWaiting })
        #expect(s.pace.waits.last == .seconds(7), "to the eighth second after it came")
        s.pace.release(after: 7)
        #expect(await LocationNoticePace.until { s.model.locationBanner == nil })
        // The app asks again and again: counted, never shown.
        for _ in 0..<3 {
            s.pace.advance(10)
            s.model.locationReceiverChanged(true)
            #expect(s.model.locationBanner == nil)
            s.pace.advance(5)
            s.model.locationReceiverChanged(false)
        }
        #expect(s.model.locationNotice.requests == 4)
        #expect(s.pace.told.count == 1, "VoiceOver is told once in the run")
    }

    @Test func aNoticeOfALongRequestGoesTwoSecondsAfterTheReceiverPowersDown() async {
        let s = setup()
        s.model.locationReceiverChanged(true)
        s.pace.advance(30)
        s.model.refreshLocationNotice()
        #expect(s.model.locationBanner == .off, "it stays as long as the receiver is powered")
        s.model.locationReceiverChanged(false)
        #expect(await LocationNoticePace.until { s.pace.isWaiting })
        #expect(s.pace.waits.last == .seconds(2))
        s.pace.release(after: 2)
        #expect(await LocationNoticePace.until { s.model.locationBanner == nil })
    }

    @Test func whenItsCauseEndsTheNoticeGoesAtOnce() {
        let s = setup(.denied)
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationBanner == .notAllowed)
        // The person allowed the location in Settings and came back.
        s.access.answer(.precise)
        #expect(s.model.locationBanner == nil)
    }

    @Test func aNewRunOfAndroidMayShowItAgainWithItsOwnCountAndVoiceOverIsToldAgain() {
        let s = setup()
        s.model.locationReceiverChanged(true)
        s.model.dismissLocationNotice()
        s.model.locationReceiverChanged(false)
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationNotice.requests == 2)
        // Android boots again inside the process.
        s.model.restart()
        #expect(s.model.locationNotice.requests == 0)
        s.model.phase = .running(.normal)
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationBanner == .off)
        #expect(s.pace.told == [LocationNoticeWords.announcement(.off), LocationNoticeWords.announcement(.off)])
        #expect(s.model.locationNotice.requests == 1)
    }

    @Test func theRunEndingTakesTheNoticeAwayKeepsTheCountAndTheNextStartBeginsAgain() {
        let s = setup(running: false)
        s.model.refreshPlan()
        s.model.start(.normal)
        s.model.finishBoot(.normal)
        s.model.locationReceiverChanged(true)
        s.model.locationReceiverChanged(false)
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationBanner == .off)
        s.model.runEnded(RunEnd(result: 0), uptimeSeconds: nil)
        #expect(s.model.locationBanner == nil)
        #expect(s.model.locationNotice.requests == 2, "the run's count stays until the next run begins")
        s.model.start(.normal)
        #expect(s.model.locationNotice.requests == 0)
        s.model.finishBoot(.normal)
        s.model.locationReceiverChanged(true)
        #expect(s.model.locationBanner == .off)
    }

    // MARK: The bug report

    private func reportText(_ model: AppModel, driver: StubDriver) async throws -> String? {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-location-report-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        model.diagnosticsDirectory = directory
        let file = try TestZip.staged(entries: ["bugreport-test.txt": Data("android\n".utf8)])
        driver.bugReport = { _ in file }
        let report = try await model.bugReportWork()({ _ in })
        defer { try? FileManager.default.removeItem(at: report) }
        return try TestZip.entries(of: report).first { $0.name == "andarium/location.txt" }
            .map { String(decoding: $0.data, as: UTF8.self) }
    }

    @Test func aBugReportSaysTheSwitchTheAccessAndTheCountAndNothingElse() async throws {
        let s = setup()
        for _ in 0..<3 {
            s.model.locationReceiverChanged(true)
            s.model.locationReceiverChanged(false)
        }
        let text = try #require(try await reportText(s.model, driver: s.driver))
        #expect(text == """
            location switch: off
            iOS location access: not asked
            times Android turned its location receiver on in the run: 3

            """)
        // Turned on and allowed, then asked once more.
        s.model.setLocation(true)
        s.access.answer(.approximate)
        s.model.locationReceiverChanged(true)
        let after = try #require(try await reportText(s.model, driver: s.driver))
        #expect(after == """
            location switch: on
            iOS location access: allowed, approximate
            times Android turned its location receiver on in the run: 4

            """)
        // Nothing of a position, an accuracy, a time of a fix or an app.
        #expect(after.filter(\.isNumber) == "4")
        for forbidden in ["latitude", "longitude", "accuracy", "package", "com."] {
            #expect(!after.lowercased().contains(forbidden), "\(forbidden)")
        }
    }

    /// A report is made only in a normal session that is running, so it says
    /// that run's count, and a restart of Android in the process begins a new one.
    @Test func aBugReportMadeInARunSaysThatRunsCountAndARestartBeginsAgain() async throws {
        let s = setup()
        s.model.locationReceiverChanged(true)
        s.model.locationReceiverChanged(false)
        s.model.locationReceiverChanged(true)
        #expect(s.model.canCreateBugReport, "a running normal session can make a report")
        let text = try #require(try await reportText(s.model, driver: s.driver))
        #expect(text.contains("in the run: 2"))
        s.model.restart()
        s.model.phase = .running(.normal)
        let again = try #require(try await reportText(s.model, driver: s.driver))
        #expect(again.contains("in the run: 0"))
    }

    @Test func aBugReportWithoutAGuestHasNoLocationFile() async throws {
        let s = setup()
        s.model.guest = nil
        #expect(s.model.locationReportEntry() == nil)
    }

    // MARK: Words

    /// Every word of the notice is in every language of the application, and
    /// none says how the position is found.
    @Test func everyWordOfTheNoticeIsTranslatedAndSaysNoGPS() throws {
        let words: [String] = LocationNoticeCause.allCases.flatMap {
            [LocationNoticeWords.title($0), LocationNoticeWords.detail($0)]
        } + [
            LocationNoticeWords.turnOn, LocationNoticeWords.notNow, LocationNoticeWords.openSettings,
            LocationNoticeWords.turnOnHint, LocationNoticeWords.openSettingsHint, LocationNoticeWords.onTitle,
            LocationNoticeWords.onDetail,
        ]
        let languages = Bundle.main.localizations.filter { $0 != "Base" }
        #expect(languages.contains("zh-Hans") && languages.contains("zh-Hant") && languages.contains("ja"), "\(languages)")
        for language in languages {
            let path = try #require(Bundle.main.path(forResource: language, ofType: "lproj"), "\(language)")
            let strings = try #require(Bundle(path: path), "\(language)")
            for word in words {
                #expect(!word.localizedCaseInsensitiveContains("GPS"), "\(word)")
                let said = strings.localizedString(forKey: word, value: "(none)", table: nil)
                if language != "en" { #expect(said != "(none)", "\(language) has no: \(word)") }
                #expect(!said.localizedCaseInsensitiveContains("GPS"), "\(language): \(said)")
            }
        }
    }

    @Test func theNoticesCausesHaveWordsOfTheirOwn() {
        let titles = LocationNoticeCause.allCases.map(LocationNoticeWords.title)
        let details = LocationNoticeCause.allCases.map(LocationNoticeWords.detail)
        #expect(Set(titles).count == 3 && Set(details).count == 3)
        #expect(LocationNoticeWords.title(.servicesOff) == LocationWords.servicesOff)
    }

    // MARK: The screen

    private func find(in node: NSObject, depth: Int = 0, _ match: (NSObject) -> Bool) -> NSObject? {
        if match(node) { return node }
        guard depth < 64 else { return nil }
        var children = (node.accessibilityElements ?? []).compactMap { $0 as? NSObject }
        if let view = node as? UIView { children += view.subviews }
        for child in children {
            if let found = find(in: child, depth: depth + 1, match) { return found }
        }
        return nil
    }

    private func waitFor(_ controller: UIViewController, _ match: (NSObject) -> Bool) async throws -> NSObject? {
        let deadline = ContinuousClock.now + .seconds(5)
        while ContinuousClock.now < deadline {
            controller.view.layoutIfNeeded()
            if let found = find(in: controller.view, match) { return found }
            try await Task.sleep(for: .milliseconds(50))
        }
        return nil
    }

    private func gone(_ controller: UIViewController, _ match: (NSObject) -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(5)
        while ContinuousClock.now < deadline {
            controller.view.layoutIfNeeded()
            if find(in: controller.view, match) == nil { return true }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return false
    }

    /// The notice drawn in a window as the session draws it: its words, and
    /// two buttons that reach the model. Accessibility must be on in the
    /// Simulator (`ApplicationAccessibilityEnabled`), or nothing is found.
    @Test func theNoticeOnTheScreenHasItsWordsAndTwoButtonsThatReachTheModel() async throws {
        let s = setup()
        s.model.locationReceiverChanged(true)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(
            rootView: SessionNoticesOverlay().environment(s.model).dynamicTypeSize(.large).frame(width: 390))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let title = try await waitFor(controller) { $0.accessibilityLabel == LocationNoticeWords.offTitle }
        guard title != nil else {
            Issue.record("The notice was not found: is application accessibility on in this Simulator?")
            return
        }
        #expect(find(in: controller.view) { $0.accessibilityLabel == LocationNoticeWords.offDetail } != nil)
        let turnOn = try #require(find(in: controller.view) {
            $0.accessibilityLabel == LocationNoticeWords.turnOn && $0.accessibilityTraits.contains(.button)
        })
        let notNow = try #require(find(in: controller.view) {
            $0.accessibilityLabel == LocationNoticeWords.notNow && $0.accessibilityTraits.contains(.button)
        })
        #expect(turnOn.accessibilityHint == LocationNoticeWords.turnOnHint)
        // Not now puts it away; Turn On is the other button of the same card.
        #expect(notNow.accessibilityActivate())
        #expect(s.model.locationBanner == nil)
        #expect(await gone(controller) { $0.accessibilityLabel == LocationNoticeWords.offTitle })
        #expect(s.model.guest?.location == false, "Not now turns nothing on")
    }

    @Test func turnOnOnTheScreenAsksIOSAndTheConfirmationReplacesTheNotice() async throws {
        let s = setup(.precise)
        s.model.locationReceiverChanged(true)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(
            rootView: SessionNoticesOverlay().environment(s.model).dynamicTypeSize(.large).frame(width: 390))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let turnOn = try await waitFor(controller) {
            $0.accessibilityLabel == LocationNoticeWords.turnOn && $0.accessibilityTraits.contains(.button)
        }
        guard let turnOn else {
            Issue.record("The notice was not found: is application accessibility on in this Simulator?")
            return
        }
        #expect(turnOn.accessibilityActivate())
        #expect(s.model.guest?.location == true)
        #expect(try await waitFor(controller) { $0.accessibilityLabel?.contains(LocationNoticeWords.onTitle) == true } != nil)
        #expect(await gone(controller) { $0.accessibilityLabel == LocationNoticeWords.offTitle })
    }

    @Test func openSettingsOnTheScreenIsTheOnlyWayOutOfARefusalAndTurnOnIsNotOffered() async throws {
        let s = setup(.denied)
        s.model.locationReceiverChanged(true)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(
            rootView: SessionNoticesOverlay().environment(s.model).dynamicTypeSize(.large).frame(width: 390))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let settings = try await waitFor(controller) {
            $0.accessibilityLabel == LocationNoticeWords.openSettings && $0.accessibilityTraits.contains(.button)
        }
        guard let settings else {
            Issue.record("The notice was not found: is application accessibility on in this Simulator?")
            return
        }
        #expect(find(in: controller.view) { $0.accessibilityLabel == LocationNoticeWords.turnOn } == nil)
        #expect(settings.accessibilityActivate())
        #expect(s.opened.settings == 1)
    }
}
