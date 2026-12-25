// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Android's screen reader in the session: the switch in Settings shows what
/// Android reports and turns it on and off through the driver; a read that a
/// change overtook never overwrites it; every read and change belongs to the
/// session it began in; and nothing turns the screen reader on but the person,
/// on the switch or on the card that asks while VoiceOver runs.
@MainActor
struct TalkBackSwitchTests {
    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private let system = SystemInfo(
        version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
    private let talkBack = ScreenReader.services[0]
    private let other = "com.example.reader/com.example.reader.Service"

    /// A guest that ran `plan`'s start to its end, with VoiceOver as given.
    private func started(
        plan: StartPlan = .normal, voiceOver: Bool = false, mode: StartMode = .normal,
        guestState: ScreenReaderState? = nil, interval: Duration = .seconds(3), guest: Guest? = nil
    ) -> (AppModel, StubDriver) {
        let model = AppModel(
            guest: guest ?? Guest.fresh(on: host), host: host, system: system, capabilities: .device,
            createRequirementBytes: 1)
        let driver = StubDriver(plan: plan)
        if let guestState { driver.screenReaderState = guestState }
        model.driver = driver
        model.voiceOverRunning = { voiceOver }
        model.screenReaderWatchInterval = interval
        // The key bar's sentence, and what comes before a change, are spoken at once here, and heard by `listen`; a test of the order reports the end itself.
        model.handOverAnnouncer = { [weak model] text, finished in
            model?.announcer(text, false, true)
            finished(true)
        }
        model.runStartAnnouncer = { _, finished in finished(true) }
        model.handBackPause = .zero
        // The hand-over before a turn-on under VoiceOver is passed at once; a test of the order waits it.
        model.handOverWait = .zero
        model.refreshPlan()
        model.start(mode)
        model.finishBoot(model.bootKind(mode))
        return (model, driver)
    }

    /// What VoiceOver is told of the model's own accord.
    private final class Said {
        var lines: [String] = []
        var queued: [Bool] = []
        var high: [Bool] = []
    }

    /// What a run's start, or a change of the screen reader, asks VoiceOver to say, and the end of it.
    private final class RunStartSpeech {
        var lines: [String] = []
        var finish: (@MainActor @Sendable (Bool) -> Void)?
    }

    /// Listens to what the model tells VoiceOver. Call it before anything awaits:
    /// the first read of a start comes as soon as the test suspends.
    private func listen(to model: AppModel) -> Said {
        let said = Said()
        model.announcer = { text, queued, high in
            said.lines.append(text)
            said.queued.append(queued)
            said.high.append(high)
        }
        return said
    }

    /// Collects what VoiceOver is given to say before a change; the test says when it has been spoken.
    private func handOver(of model: AppModel) -> RunStartSpeech {
        let spoken = RunStartSpeech()
        model.handOverAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        return spoken
    }

    private func reading(_ services: [String], installed: String? = nil) -> ScreenReaderState {
        ScreenReaderState(installedService: installed ?? talkBack, enabledServices: services)
    }

    /// Waits, within a bound, until `done` holds, and records a failure where
    /// it does not: a wait is the assertion of what it waited for.
    private func settle(sourceLocation: SourceLocation = #_sourceLocation, _ done: () -> Bool) async throws {
        let deadline = ContinuousClock.now + .seconds(5)
        while !done() {
            guard ContinuousClock.now < deadline else {
                Issue.record(
                    "What the test waited for did not happen within 5 seconds.", sourceLocation: sourceLocation)
                return
            }
            try await Task.sleep(for: .milliseconds(10))
        }
    }

    /// Reads once, as Settings does, and returns what the switch shows.
    private func read(_ model: AppModel) async -> ScreenReaderRow {
        await model.refreshScreenReader()
        return model.screenReaderRow
    }

    // MARK: The switch

    @Test func theSwitchShowsWhatAndroidReports() async throws {
        let (model, driver) = started()
        #expect(model.screenReaderRow == .checking)
        #expect(await read(model) == .off)
        // A change made in Android's own settings reaches the switch.
        driver.screenReaderState = reading([talkBack])
        #expect(await read(model) == .on)
        #expect(model.session.reader.isOn)
    }

    @Test func aReadThatGetsNoAnswerIsUnknownNotTheLastState() async throws {
        let (model, driver) = started()
        #expect(await read(model) == .off)
        driver.screenReaderState = reading([talkBack])
        #expect(await read(model) == .on)
        driver.screenReaderState = nil
        #expect(await read(model) == .couldntCheck)
        #expect(!model.session.reader.isOn)
        #expect(!model.screenReaderCanChange)
        // Try Again reads again.
        driver.screenReaderState = reading([])
        #expect(await read(model) == .off)
        #expect(model.screenReaderCanChange)
    }

    @Test func theSwitchTurnsTheScreenReaderOnAndOffNamingTheService() async throws {
        let (model, driver) = started()
        _ = await read(model)
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .on }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
        // Asking for the state it is in already changes nothing.
        model.setScreenReader(true)
        #expect(driver.screenReaderChanges.count == 1)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(driver.screenReaderChanges.map(\.on) == [true, false])
        // No alert closes Settings: a failure is told where the person is.
        #expect(model.alert == nil)
    }

    @Test func aSystemWithoutAScreenReaderOffersNoSwitchToTurn() async throws {
        let (model, driver) = started(guestState: ScreenReaderState(installedService: nil, enabledServices: []))
        #expect(await read(model) == .unavailable)
        #expect(!model.screenReaderCanChange)
        model.setScreenReader(true)
        try await Task.sleep(for: .milliseconds(50))
        #expect(driver.screenReaderChanges.isEmpty)
    }

    @Test func recoveryHasNoScreenReader() async throws {
        let (model, driver) = started(voiceOver: true, mode: .recovery)
        #expect(!model.offersScreenReader)
        await model.refreshScreenReader()
        model.setScreenReader(true)
        try await Task.sleep(for: .milliseconds(50))
        #expect(driver.screenReaderReads == 0 && driver.screenReaderChanges.isEmpty)
        #expect(model.session.reader.card == nil)
    }

    @Test func aFileTransferHoldsTheSwitchAndSaysUntilWhen() async throws {
        let (model, driver) = started()
        #expect(await read(model) == .off)
        model.busy = BusyState(title: "Working", detail: "Detail", progress: 0)
        #expect(model.screenReaderRow == .waitsForTransfer)
        #expect(!model.screenReaderCanChange)
        model.setScreenReader(true)
        await model.refreshScreenReader()
        #expect(driver.screenReaderChanges.isEmpty)
        #expect(driver.screenReaderReads == 1)
        model.busy = nil
        #expect(model.screenReaderRow == .off)
    }

    // MARK: Failures

    @Test func aChangeThatFailsSaysSoOnTheRowAndReadsAgain() async throws {
        let (model, driver) = started()
        _ = await read(model)
        let reason = "The virtual machine couldn\u{2019}t change Android\u{2019}s screen reader."
        driver.screenReaderError = AdbFailure(message: reason)
        let reads = driver.screenReaderReads
        model.setScreenReader(true)
        try await settle { model.session.reader.failure != nil && driver.screenReaderReads > reads }
        #expect(model.screenReaderRow == .failed(turningOn: true, reason: reason))
        #expect(model.screenReaderRow.line == ScreenReaderWords.didntChange(turningOn: true))
        #expect(model.alert == nil)
        #expect(!model.session.reader.isOn)
        // Try Again after the cause is gone.
        driver.screenReaderError = nil
        model.setScreenReader(true)
        try await settle { model.screenReaderRow == .on }
        #expect(model.session.reader.failure == nil)
    }

    // MARK: Reads and changes that overlap

    @Test func aReadThatAnsweredAfterAChangeNeverOverwritesIt() async throws {
        let (model, driver) = started()
        _ = await read(model)
        // The next read leaves before the change and answers after it ended.
        driver.screenReaderReadDelays = [.zero, .milliseconds(400)]
        let late = Task { await model.refreshScreenReader() }
        try await settle { driver.screenReaderReads == 2 }
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.isOn }
        await late.value
        #expect(model.screenReaderRow == .on)
        #expect(model.session.reader.isOn)
    }

    /// The same in the other direction: a read that left while it was on and
    /// answered after it was turned off.
    @Test func aReadThatAnsweredAfterTurningItOffNeverOverwritesIt() async throws {
        let (model, driver) = started(guestState: reading([talkBack]))
        _ = await read(model)
        #expect(model.screenReaderRow == .on)
        driver.screenReaderReadDelays = [.zero, .milliseconds(400)]
        let late = Task { await model.refreshScreenReader() }
        try await settle { driver.screenReaderReads == 2 }
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && !model.session.reader.isOn }
        await late.value
        #expect(model.screenReaderRow == .off)
        #expect(!model.session.reader.isOn)
        #expect(driver.screenReaderState?.enabledServices == [])
    }

    /// A read that began while a change ran saw Android half way: it never
    /// applies, whatever it answers.
    @Test func aReadThatBeganDuringAChangeNeverApplies() {
        let reader = ScreenReaderSession()
        let before = reading([])
        #expect(reader.apply(read: before, reader.beginRead()))
        #expect(reader.beginChange(turningOn: true))
        let during = reader.beginRead()
        #expect(!reader.apply(read: nil, during))
        #expect(!reader.apply(read: reading([talkBack]), during))
        #expect(reader.state == before)
        #expect(!reader.readFailed)
        reader.finishChange(reading([talkBack]))
        #expect(reader.isOn)
    }

    /// While a change runs the model does not ask Android at all: a read would
    /// wait behind it on the same channel.
    @Test func nothingIsReadWhileAChangeRuns() async throws {
        let (model, driver) = started()
        _ = await read(model)
        driver.screenReaderChangeDelay = .milliseconds(300)
        let reads = driver.screenReaderReads
        model.setScreenReader(true)
        try await settle { driver.screenReaderChanges.count == 1 }
        await model.refreshScreenReader()
        await model.refreshScreenReader()
        #expect(driver.screenReaderReads == reads, "a read began while the change ran")
        #expect(model.screenReaderRow == .switching(turningOn: true))
        try await settle { model.session.reader.changing == nil }
        #expect(model.screenReaderRow == .on)
    }

    @Test func aNewerReadIsNotOverwrittenByAnOlderOne() async throws {
        let (model, driver) = started()
        _ = await read(model)
        // The older read answers last, with what Android held before.
        driver.screenReaderReadDelays = [.zero, .milliseconds(300)]
        let older = Task { await model.refreshScreenReader() }
        try await settle { driver.screenReaderReads == 2 }
        driver.screenReaderState = reading([talkBack])
        await model.refreshScreenReader()
        #expect(model.screenReaderRow == .on)
        await older.value
        #expect(model.screenReaderRow == .on)
    }

    // MARK: Changes that end half way

    private func guestOn(setting: Bool = true) -> ScreenReaderState {
        ScreenReaderState(installedService: talkBack, enabledServices: [talkBack], accessibilitySetting: setting)
    }

    /// The list was written and `accessibility_enabled` was not: Android shows
    /// the screen reader off while it holds the list that was asked for, and
    /// what a later read finds there is not the change that was asked for.
    @Test func aChangeThatWroteTheListThenFailedStaysUnconfirmedWhenItReadsAgain() async throws {
        let (model, driver) = started(guestState: guestOn())
        _ = await read(model)
        #expect(model.screenReaderRow == .on)
        driver.screenReaderChangeFailsAfterListWrite = true
        model.setScreenReader(false)
        // The read after the failure finds the list empty and the switch on.
        try await settle { model.session.reader.failure != nil && model.session.reader.state?.enabledServices == [] }
        #expect(
            driver.screenReaderState
                == ScreenReaderState(
                    installedService: talkBack, enabledServices: [], accessibilitySetting: true))
        guard case .failed(let on, _) = model.screenReaderRow else {
            Issue.record("The row is \(model.screenReaderRow), not a failure.")
            return
        }
        #expect(!on)
        #expect(model.screenReaderRow.offersTryAgain)
    }

    /// The change's own report that the list and the switch disagree is not a
    /// change that happened, whichever way it went.
    @Test func aReportWhoseListAndSwitchDisagreeIsNotAChange() async throws {
        let (model, driver) = started(guestState: guestOn())
        let said = listen(to: model)
        _ = await read(model)
        driver.screenReaderChangeReport = ScreenReaderState(
            installedService: talkBack, enabledServices: [], accessibilitySetting: true)
        model.setScreenReader(false)
        try await settle { model.session.reader.failure != nil }
        #expect(model.screenReaderRow == .failed(turningOn: false, reason: ScreenReaderWords.notReady))
        #expect(said.lines == [ScreenReaderWords.changeFailure(turningOn: false, reason: ScreenReaderWords.notReady)])
        #expect(model.session.reader.changing == nil)
    }

    /// A list that names the screen reader while Android's switch is off is not
    /// "on": Android does not run it.
    @Test func aListThatNamesItWhileAccessibilityIsOffIsOff() async throws {
        let (model, _) = started(guestState: guestOn(setting: false))
        #expect(await read(model) == .off)
        #expect(!model.session.reader.isOn)
        #expect(!(GuestLayer.accessibility(of: model)?.directTouch ?? false))
    }

    /// The service a change writes is the one it was given: a guest whose
    /// system now has the other TalkBack does not show the screen reader on.
    @Test func aServiceTheGuestNoLongerHasIsNotTheScreenReaderOn() async throws {
        let (model, driver) = started()
        _ = await read(model)
        driver.screenReaderState = ScreenReaderState(installedService: ScreenReader.services[1], enabledServices: [])
        model.setScreenReader(true)
        try await settle { model.session.reader.failure != nil }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
        #expect(driver.screenReaderState?.enabledServices == [talkBack])
        #expect(model.screenReaderRow == .failed(turningOn: true, reason: ScreenReaderWords.notReady))
    }

    // MARK: A session's own

    /// How a run ends: the guest powers off, or Android restarts in place.
    /// Either way the session is replaced.
    enum RunsEnd: CaseIterable, Sendable {
        case poweredOff, restarted
    }

    private func end(_ model: AppModel, _ how: RunsEnd) {
        switch how {
        case .poweredOff: model.powerOff()
        case .restarted: model.restart()
        }
    }

    /// Nothing of the session that ended is in the one that follows: no state,
    /// card, failure or alert, nothing begun, and nothing said to VoiceOver.
    private func expectNothingCarriedOver(
        _ model: AppModel, _ said: Said, sourceLocation: SourceLocation = #_sourceLocation
    ) {
        let reader = model.session.reader
        #expect(reader.state == nil, sourceLocation: sourceLocation)
        #expect(reader.changing == nil && reader.failure == nil, sourceLocation: sourceLocation)
        #expect(reader.card == nil && reader.cardFailure == nil, sourceLocation: sourceLocation)
        #expect(!reader.toldOn && reader.outstandingOperations == 0, sourceLocation: sourceLocation)
        #expect(model.alert == nil, sourceLocation: sourceLocation)
        #expect(said.lines.isEmpty, "\(said.lines)", sourceLocation: sourceLocation)
    }

    /// The session's operations are its own: they end with it, and nothing
    /// begins in a session that ended.
    @Test func aSessionThatEndedCancelsItsOperationsAndStartsNone() async throws {
        final class Flags { var cancelled = false; var started = false }
        let flags = Flags()
        let reader = ScreenReaderSession()
        reader.run {
            do { try await Task.sleep(for: .seconds(30)) } catch { flags.cancelled = true }
        }
        #expect(reader.outstandingOperations == 1)
        reader.end()
        #expect(reader.outstandingOperations == 0 && reader.ended)
        try await settle { flags.cancelled }
        reader.run { flags.started = true }
        try await Task.sleep(for: .milliseconds(50))
        #expect(!flags.started && reader.outstandingOperations == 0)
    }

    @Test func anOperationThatFinishedIsNoLongerKept() async throws {
        let reader = ScreenReaderSession()
        reader.run {}
        try await settle { reader.outstandingOperations == 0 }
        #expect(!reader.ended)
    }

    /// The window the review found: the session ends between the person's
    /// action and the task that carries it out, which has not begun.
    @Test(arguments: RunsEnd.allCases)
    func aChangeNotYetBegunNeverReachesAndroid(_ how: RunsEnd) async throws {
        let (model, driver) = started()
        let said = listen(to: model)
        _ = await read(model)
        let old = model.session
        model.setScreenReader(true)
        #expect(old.reader.outstandingOperations == 1)
        #expect(driver.screenReaderChanges.isEmpty)
        end(model, how)
        #expect(old.reader.outstandingOperations == 0)
        try await Task.sleep(for: .milliseconds(100))
        #expect(driver.screenReaderChanges.isEmpty, "the change reached Android after its run ended")
        #expect(driver.screenReaderState == ScreenReaderState(installedService: talkBack, enabledServices: []))
        expectNothingCarriedOver(model, said)
    }

    @Test(arguments: RunsEnd.allCases)
    func openingSettingsNotYetBegunNeverReachesAndroid(_ how: RunsEnd) async throws {
        let (model, driver) = started()
        let said = listen(to: model)
        let old = model.session
        model.openAccessibilitySettings()
        #expect(old.reader.outstandingOperations == 1)
        end(model, how)
        try await Task.sleep(for: .milliseconds(100))
        #expect(driver.accessibilitySettingsCalls == 0, "Settings opened on Android after its run ended")
        expectNothingCarriedOver(model, said)
    }

    /// A change that waits for Android's connection when its run ends is
    /// cancelled there: nothing is written, and nothing is said of it.
    @Test(arguments: RunsEnd.allCases)
    func aChangeWaitingForAndroidIsCancelledWithItsRun(_ how: RunsEnd) async throws {
        let (model, driver) = started()
        let said = listen(to: model)
        _ = await read(model)
        driver.screenReaderChangeDelay = .seconds(30)
        let old = model.session
        model.setScreenReader(true)
        try await settle { driver.screenReaderChanges.count == 1 }
        #expect(old.reader.outstandingOperations == 1)
        end(model, how)
        try await settle { driver.screenReaderCancelled == 1 }
        #expect(driver.screenReaderState == ScreenReaderState(installedService: talkBack, enabledServices: []))
        expectNothingCarriedOver(model, said)
    }

    @Test(arguments: RunsEnd.allCases)
    func openingSettingsWaitingForAndroidIsCancelledWithItsRun(_ how: RunsEnd) async throws {
        let (model, driver) = started()
        let said = listen(to: model)
        driver.accessibilitySettingsDelay = .seconds(30)
        model.openAccessibilitySettings()
        try await settle { driver.accessibilitySettingsCalls == 1 }
        end(model, how)
        try await settle { driver.screenReaderCancelled == 1 }
        #expect(driver.accessibilitySettingsOpened == 0)
        expectNothingCarriedOver(model, said)
    }

    /// A change that reaches Android and answers after its run ended, as a
    /// connection that does not stop would: the guest has changed, and the
    /// next session is told nothing.
    @Test(arguments: RunsEnd.allCases)
    func aChangeThatAnswersAfterItsRunLeavesTheNextSessionAlone(_ how: RunsEnd) async throws {
        let (model, driver) = started()
        let said = listen(to: model)
        _ = await read(model)
        driver.screenReaderRepliesAfterCancel = true
        driver.screenReaderChangeDelay = .milliseconds(200)
        model.setScreenReader(true)
        try await settle { driver.screenReaderChanges.count == 1 }
        end(model, how)
        try await settle { driver.screenReaderState?.enabledServices == [talkBack] }
        try await Task.sleep(for: .milliseconds(100))
        expectNothingCarriedOver(model, said)
    }

    @Test(arguments: RunsEnd.allCases)
    func aFailedChangeAfterTheRunSaysNothingToTheNextSession(_ how: RunsEnd) async throws {
        let (model, driver) = started()
        let said = listen(to: model)
        _ = await read(model)
        driver.screenReaderRepliesAfterCancel = true
        driver.screenReaderChangeDelay = .milliseconds(200)
        driver.screenReaderError = AdbFailure(.io(EIO), activity: .screenReader)
        model.setScreenReader(true)
        try await settle { driver.screenReaderChanges.count == 1 }
        end(model, how)
        try await settle { driver.screenReaderErrorsThrown == 1 }
        try await Task.sleep(for: .milliseconds(100))
        expectNothingCarriedOver(model, said)
    }

    @Test(arguments: RunsEnd.allCases)
    func aLateErrorOpeningSettingsIsNotTheNextSessions(_ how: RunsEnd) async throws {
        let (model, driver) = started()
        let said = listen(to: model)
        driver.screenReaderRepliesAfterCancel = true
        driver.accessibilitySettingsDelay = .milliseconds(200)
        driver.accessibilitySettingsError = AdbFailure(message: "The guest refused.")
        model.openAccessibilitySettings()
        try await settle { driver.accessibilitySettingsCalls == 1 }
        end(model, how)
        try await settle { driver.accessibilitySettingsErrorsThrown == 1 }
        try await Task.sleep(for: .milliseconds(100))
        expectNothingCarriedOver(model, said)
    }

    /// The same error in the session that asked is shown, so the row above is
    /// not an alert that never comes.
    @Test func anErrorOpeningSettingsInItsOwnSessionIsShown() async throws {
        let (model, driver) = started()
        driver.accessibilitySettingsError = AdbFailure(message: "The guest refused.")
        model.openAccessibilitySettings()
        try await settle { model.alert != nil }
        #expect(model.alert?.title == ScreenReaderWords.androidSettings)
        #expect(model.alert?.message == "The guest refused.")
        #expect(driver.accessibilitySettingsOpened == 0)
    }

    @Test(arguments: RunsEnd.allCases)
    func aReadThatAnswersAfterItsRunLeavesTheNextSessionAlone(_ how: RunsEnd) async throws {
        let (model, driver) = started(voiceOver: true, guestState: reading([talkBack]), interval: .seconds(60))
        let said = listen(to: model)
        try await settle { model.session.reader.isOn }
        said.lines.removeAll()
        said.queued.removeAll()
        said.high.removeAll()
        driver.screenReaderReadDelays = Array(repeating: .zero, count: driver.screenReaderReads) + [.milliseconds(300)]
        let reads = driver.screenReaderReads
        let late = Task { await model.refreshScreenReader() }
        try await settle { driver.screenReaderReads == reads + 1 }
        end(model, how)
        await late.value
        expectNothingCarriedOver(model, said)
    }

    @Test func theLoopThatReadsEndsWithTheSession() async throws {
        let (model, driver) = started(voiceOver: true, interval: .milliseconds(20))
        try await settle { driver.screenReaderReads >= 3 }
        let old = model.session
        #expect(old.reader.watcher != nil)
        model.powerOff()
        #expect(old.reader.watcher == nil && old.reader.ended)
        let reads = driver.screenReaderReads
        try await Task.sleep(for: .milliseconds(200))
        #expect(driver.screenReaderReads <= reads + 1)
    }

    /// Reads begin with VoiceOver, stop when it stops, begin again when it
    /// does, and stop with the run: the count of reads shows each.
    @Test func theLoopStartsStopsAndStartsAgain() async throws {
        let (model, driver) = started(voiceOver: true, interval: .milliseconds(20))
        try await settle { driver.screenReaderReads >= 3 }
        #expect(model.session.reader.watcher != nil)
        var running = true
        model.voiceOverRunning = { running }
        running = false
        model.voiceOverStatusChanged()
        #expect(model.session.reader.watcher == nil)
        let stopped = driver.screenReaderReads
        try await Task.sleep(for: .milliseconds(150))
        #expect(driver.screenReaderReads <= stopped + 1, "reads went on after VoiceOver stopped")
        running = true
        model.voiceOverStatusChanged()
        let restarted = driver.screenReaderReads
        try await settle { driver.screenReaderReads >= restarted + 3 }
        #expect(model.session.reader.watcher != nil)
        let old = model.session
        model.powerOff()
        #expect(old.reader.watcher == nil)
        let ended = driver.screenReaderReads
        try await Task.sleep(for: .milliseconds(150))
        #expect(driver.screenReaderReads <= ended + 1, "reads went on after the run ended")
    }

    // MARK: Reading only when it is needed

    @Test func withoutVoiceOverNothingReadsUntilSettingsOpens() async throws {
        let (model, driver) = started(voiceOver: false, interval: .milliseconds(20))
        #expect(model.offersScreenReader && model.session.reader.watcher == nil)
        try await Task.sleep(for: .milliseconds(150))
        #expect(driver.screenReaderReads == 0)
        let watcher = Task { await model.watchSettings() }
        defer { watcher.cancel() }
        try await settle { driver.screenReaderReads > 0 }
        #expect(driver.screenReaderReads > 0)
        #expect(model.session.reader.settingsOpen == 1)
        watcher.cancel()
        await watcher.value
        #expect(model.session.reader.settingsOpen == 0)
    }

    @Test func underVoiceOverTheDisplayFollowsAChangeMadeInAndroid() async throws {
        let (model, driver) = started(voiceOver: true, interval: .milliseconds(20))
        try await settle { model.session.reader.state != nil }
        driver.screenReaderState = reading([talkBack])
        try await settle { model.session.reader.isOn }
        #expect(model.session.reader.isOn)
        #expect(
            ScreenReaderWords.displayHint(model.session.reader, edge: nil, offersAction: false)
                == ScreenReaderWords.sentences(ScreenReaderWords.displayHintDirect, ScreenReaderWords.wayBack(nil)))
    }

    /// The display is a direct-touch area exactly while Android's screen reader
    /// is on, so VoiceOver speaks and touches reach Android only then; a read
    /// that gets no answer leaves VoiceOver in charge.
    @Test func theDisplaysDirectTouchFollowsTheState() async throws {
        let (model, driver) = started(voiceOver: true, interval: .milliseconds(20))
        try await settle { model.session.reader.state != nil }
        #expect(GuestLayer.accessibility(of: model)?.directTouch == false)
        driver.screenReaderState = reading([talkBack])
        try await settle { model.session.reader.isOn }
        let on = GuestLayer.accessibility(of: model)
        #expect(on?.directTouch == true)
        #expect(on?.value == ScreenReaderWords.displayValue(model.session.reader))
        driver.screenReaderState = nil
        try await settle { model.session.reader.readFailed }
        #expect(GuestLayer.accessibility(of: model)?.directTouch == false)
        driver.screenReaderState = reading([other])
        try await settle { model.session.reader.state != nil }
        #expect(GuestLayer.accessibility(of: model)?.directTouch == false)
        // The display is described only while the session shows it.
        model.phase = .home
        #expect(GuestLayer.accessibility(of: model) == nil)
    }

    /// What a run's start tells VoiceOver: the sentence that says what the run
    /// is and where its keys are (the key bar, with VoiceOver on) goes as an announcement of its own (as the
    /// argument of the screen change it is not spoken; its priority is the
    /// model's `runStartAnnouncer`, which a test replaces), and the display's
    /// direct-touch element takes VoiceOver's focus only once it has been spoken.
    @Test func theRunStartSentenceIsAnnouncedAndTheDisplayWaitsForItsEnd() throws {
        let (model, _) = started(voiceOver: true, guestState: reading([talkBack]))
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        // VoiceOver runs and there is no fold: the run has the key bar, and the sentence says where it is.
        #expect(model.keyBarApplies)
        model.announceRunStart(.running(.normal))
        #expect(spoken.lines == [try #require(RootView.spoken(.running(.normal), keyBar: true))])
        #expect(model.session.reader.runStartAnnouncing)
        #expect(!model.displayMayTakeFocus)
        spoken.finish?(false)
        #expect(!model.session.reader.runStartAnnouncing)
        #expect(model.displayMayTakeFocus)
        model.announceRunStart(.running(.recovery))
        #expect(spoken.lines.last == RootView.spoken(.running(.recovery), keyBar: true))
        #expect(spoken.lines.count == 2)
    }

    /// The display says nothing of the screen reader's state while the run's
    /// sentence is spoken and Android has not been read: VoiceOver composes
    /// what it says on landing there now and speaks it after the sentence, so
    /// "checking" would be stale. The value comes with the read.
    @Test func theDisplayHasNoValueWhileTheSentenceIsSpokenAndTheStateIsUnread() async throws {
        let (model, _) = started(voiceOver: true, interval: .milliseconds(20))
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        model.announceRunStart(.running(.normal))
        #expect(model.session.reader.state == nil)
        #expect(GuestLayer.accessibility(of: model)?.value == nil)
        #expect(GuestLayer.accessibility(of: model)?.label == ScreenReaderWords.displayLabel)
        // Once Android has been read the value is no longer stale, though the
        // sentence is still being spoken.
        try await settle { model.session.reader.state != nil }
        #expect(GuestLayer.accessibility(of: model)?.value != nil)
        spoken.finish?(true)
        #expect(GuestLayer.accessibility(of: model)?.value != nil)
    }

    /// The card that asks waits for the run-start sentence's end: its focus
    /// would cut the sentence off. Where the sentence ends, the card rises at
    /// once.
    @Test func theCardWaitsForTheRunStartSentenceAndRisesAtItsEnd() async throws {
        let (model, _) = started(voiceOver: true, interval: .milliseconds(20))
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        // Before the first read: the card would rise as soon as Android answers.
        model.announceRunStart(.running(.normal))
        try await settle { model.session.reader.state != nil }
        try await Task.sleep(for: .milliseconds(150))
        #expect(model.session.reader.card == nil)
        #expect(model.session.reader.runStartAnnouncing)
        spoken.finish?(true)
        #expect(model.session.reader.card == .ask)
        #expect(!model.session.reader.runStartAnnouncing)
    }

    /// Where VoiceOver never says the sentence is done, the card and the
    /// display go on after the bound.
    @Test func theCardAndTheDisplayGoOnAfterTheBoundWhereNoEndComes() async throws {
        let (model, _) = started(voiceOver: true, interval: .milliseconds(20))
        model.runStartBound = .seconds(1)
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        model.announceRunStart(.running(.normal))
        try await settle { model.session.reader.state != nil }
        try await Task.sleep(for: .milliseconds(100))
        #expect(model.session.reader.card == nil)
        try await settle { model.session.reader.card == .ask }
        #expect(!model.session.reader.runStartAnnouncing)
        // An end that comes late changes nothing.
        spoken.finish?(true)
        #expect(model.session.reader.card == .ask)
        model.session.reader.card = nil
        #expect(model.displayMayTakeFocus)
    }

    /// The news that the screen reader is on is at high priority, so the
    /// display's own speech does not cut it off, and at a run start where
    /// something covers the display it waits for the run's sentence rather
    /// than over it.
    @Test func theNewsThatTheScreenReaderIsOnIsHighPriorityAndWaitsForTheRunStartSentence() async throws {
        let (model, _) = started(voiceOver: true, guestState: reading([talkBack]), interval: .milliseconds(20))
        let said = listen(to: model)
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        model.alert = AppAlert(title: "Title", message: "Message")
        model.announceRunStart(.running(.normal))
        try await settle { model.session.reader.isOn }
        try await Task.sleep(for: .milliseconds(100))
        #expect(said.lines.isEmpty)
        spoken.finish?(true)
        #expect(said.lines == [ScreenReaderWords.announcement(on: true, edge: model.session.keysEdge)])
        #expect(said.high == [true])
    }

    /// At a run start where the screen reader was on and nothing covers the
    /// display, the sentence is all VoiceOver is told: the display, which then
    /// takes the focus, carries the state and the way back.
    @Test func aRunStartWhereTheScreenReaderIsOnSaysNoNewsAfterTheSentence() async throws {
        let (model, _) = started(voiceOver: true, guestState: reading([talkBack]), interval: .milliseconds(20))
        let said = listen(to: model)
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        model.announceRunStart(.running(.normal))
        try await settle { model.session.reader.isOn }
        try await Task.sleep(for: .milliseconds(100))
        #expect(!model.session.reader.toldOn)
        #expect(!model.displayMayTakeFocus)
        spoken.finish?(true)
        #expect(model.session.reader.toldOn)
        #expect(model.displayMayTakeFocus)
        try await Task.sleep(for: .milliseconds(100))
        #expect(said.lines.isEmpty)
        #expect(spoken.lines.count == 1)
    }

    /// Turned on while the run's sentence is spoken, the reader waits for it and for the notice after it: neither is
    /// cut, and Android speaks over none of them.
    @Test func aTurnOnWhileTheRunStartSentenceIsSpokenWaitsForItAndThenForTheNotice() async throws {
        let (model, driver) = started(voiceOver: true, interval: .milliseconds(20))
        let said = listen(to: model)
        let sentence = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            sentence.lines.append(text)
            sentence.finish = finished
        }
        let spoken = handOver(of: model)
        model.announceRunStart(.running(.normal))
        try await settle { model.session.reader.state != nil }
        model.setScreenReader(true)
        try await Task.sleep(for: .milliseconds(100))
        #expect(spoken.lines.isEmpty)
        #expect(driver.screenReaderChanges.isEmpty)
        sentence.finish?(true)
        try await settle { !spoken.lines.isEmpty }
        try await Task.sleep(for: .milliseconds(100))
        #expect(spoken.lines == [ScreenReaderWords.announcement(on: true, edge: model.session.keysEdge)])
        #expect(driver.screenReaderChanges.isEmpty)
        spoken.finish?(true)
        try await settle { model.session.reader.isOn && model.session.reader.changing == nil }
        try await Task.sleep(for: .milliseconds(100))
        #expect(spoken.lines.count == 1)
        #expect(said.lines.isEmpty)
    }

    @Test func aScreenThatSpeaksForItselfAnnouncesNothingAtItsStart() throws {
        let (model, _) = started(voiceOver: true)
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        for phase in [Phase.home, .booting(.normal), .failed] {
            model.announceRunStart(phase)
        }
        #expect(spoken.lines.isEmpty)
        #expect(!model.session.reader.runStartAnnouncing)
    }

    @Test func withoutVoiceOverTheRunStartAnnouncesNothingAndWaitsForNothing() throws {
        let (model, _) = started(voiceOver: false)
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        model.announceRunStart(.running(.normal))
        #expect(spoken.lines.isEmpty)
        #expect(!model.session.reader.runStartAnnouncing)
        #expect(model.displayMayTakeFocus)
    }

    /// Something over the display keeps VoiceOver's focus from going to it: the
    /// card that asks, a Settings sheet, a busy or low-space screen, an alert.
    @Test func theDisplayTakesNoFocusFromWhatCoversIt() throws {
        let (model, _) = started(voiceOver: true, guestState: reading([talkBack]))
        #expect(model.displayMayTakeFocus)
        model.session.reader.card = .ask
        #expect(!model.displayMayTakeFocus)
        model.session.reader.card = nil
        model.sessionSettingsOpen = true
        #expect(!model.displayMayTakeFocus)
        model.sessionSettingsOpen = false
        #expect(model.displayMayTakeFocus)
        model.alert = AppAlert(title: "A", message: "B")
        #expect(!model.displayMayTakeFocus)
        model.alert = nil
        model.phase = .home
        #expect(!model.displayMayTakeFocus)
    }

    /// The sheets and questions of the screens stand over the display too, and so does the text message bar:
    /// while a person is in one of them, the display asks VoiceOver for no focus.
    @Test func theDisplayTakesNoFocusFromASheetAQuestionOrTheTextMessageBar() async throws {
        let (model, _) = started(voiceOver: true, guestState: reading([talkBack]))
        _ = await read(model)
        func covered(_ what: String, sourceLocation: SourceLocation = #_sourceLocation) {
            #expect(!model.displayUncovered, "\(what)", sourceLocation: sourceLocation)
            #expect(GuestLayer.accessibility(of: model)?.takesFocus == false, "\(what)", sourceLocation: sourceLocation)
        }
        #expect(model.displayUncovered)
        #if FEEDBACK_MAIL
        model.feedbackSheetOpen = true
        #expect(model.feedbackSheetOpen)
        covered("Send feedback")
        model.feedbackSheetOpen = false
        model.feedbackFromBoot = true
        #expect(model.feedbackFromBoot)
        covered("Send feedback from the boot screen")
        model.feedbackFromBoot = false
        #endif
        model.shareSheetUp = true
        covered("the share sheet of a bug report")
        model.shareSheetUp = false
        model.previewThermalNotice()
        model.askToTurnOffHeatLimit()
        #expect(model.askingToTurnOffHeatLimit)
        covered("the heat question")
        model.cancelTurnOffHeatLimit()
        model.legacyInstallQuestion = LegacyInstallQuestion(target: LegacyTarget(appLevel: 7, requiredLevel: 24))
        covered("the question about an older app")
        model.legacyInstallQuestion = nil
        #expect(model.displayUncovered)
        model.session.textMessage.open(sender: "Andarium")
        #expect(model.session.textMessage.isOpen)
        covered("the text message bar")
        model.session.textMessage.close()
        #expect(model.displayUncovered)
    }

    // MARK: The key bar's sentence

    /// VoiceOver comes on in a run that has been going: the sentence that says what the keys are now goes
    /// through the run start's announcer and its hold, as the run's own start sentence does.
    @Test func theCardWaitsForTheKeyBarSentenceWhereVoiceOverComesOnInARunAndRisesAtItsEnd() async throws {
        let (model, _) = started(voiceOver: true, guestState: reading([]), interval: .milliseconds(20))
        let said = listen(to: model)
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        model.followVoiceOver()
        #expect(model.keyBarShown)
        // The sentence is said by the announcer that reports its end, and as nothing else.
        #expect(spoken.lines == [try #require(RootView.spoken(.running(.normal), keyBar: true))])
        #expect(said.lines.isEmpty)
        #expect(model.session.reader.runStartAnnouncing)
        #expect(!model.displayMayTakeFocus)
        // Android is read, and the card that asks about its screen reader would rise now, over the sentence.
        try await settle { model.session.reader.state != nil }
        try await Task.sleep(for: .milliseconds(150))
        #expect(model.session.reader.card == nil, "the card's focus would cut the sentence off")
        spoken.finish?(true)
        #expect(!model.session.reader.runStartAnnouncing)
        #expect(model.session.reader.card == .ask, "the card's title is heard after the sentence")
        #expect(said.lines.isEmpty)
    }

    @Test func theNewsThatTheScreenReaderIsOnWaitsForTheKeyBarSentenceToo() async throws {
        let (model, _) = started(voiceOver: true, guestState: reading([talkBack]), interval: .milliseconds(20))
        let said = listen(to: model)
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        // Something covers the display, so that the display's own words do not carry the news.
        model.sheet = .info
        model.followVoiceOver()
        try await settle { model.session.reader.state != nil }
        try await Task.sleep(for: .milliseconds(150))
        #expect(said.lines.isEmpty, "the news would talk over the sentence")
        #expect(!model.session.reader.toldOn)
        spoken.finish?(true)
        #expect(said.lines == [ScreenReaderWords.announcement(on: true, edge: model.session.keysEdge)])
        #expect(said.high == [true])
    }

    @Test func anAlertIsNotOfferedWhileAnySentenceOfTheRunIsSpokenAndIsAfterIt() throws {
        let (model, _) = started(voiceOver: true, guestState: reading([]), interval: .milliseconds(20))
        model.announcer = { _, _, _ in }
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        #expect(!model.alertOfferWaits)
        model.followVoiceOver()
        model.alert = AppAlert(title: "Title", message: "Message")
        #expect(model.alertOfferWaits)
        spoken.finish?(true)
        #expect(!model.alertOfferWaits)
        // The same where the run's own start sentence is the one spoken.
        model.alert = nil
        model.announceRunStart(.running(.normal))
        model.alert = AppAlert(title: "Another", message: "Message")
        #expect(model.alertOfferWaits)
        spoken.finish?(true)
        #expect(!model.alertOfferWaits)
    }

    @Test func theSentenceFollowsTheAnswerOfAnAlertThatIsUpWhereVoiceOverComesOn() throws {
        let (model, _) = started(voiceOver: true, guestState: reading([]), interval: .milliseconds(20))
        model.announcer = { _, _, _ in }
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        model.alert = AppAlert(title: "Title", message: "Message")
        let alertID = try #require(model.alert?.id)
        model.followVoiceOver()
        #expect(model.keyBarShown)
        #expect(spoken.lines.isEmpty, "the alert has VoiceOver's focus and is being read")
        #expect(!model.session.reader.runStartAnnouncing)
        model.answerAlert(alertID)
        #expect(spoken.lines == [try #require(RootView.spoken(.running(.normal), keyBar: true))])
        #expect(model.session.reader.runStartAnnouncing)
        // Told once, and not again by a later alert's answer.
        model.alert = AppAlert(title: "Next", message: "Message")
        model.alert = nil
        #expect(spoken.lines.count == 1)
    }

    @Test func theHoldEndsWhereVoiceOverGoesOffWhileTheSentenceIsSpoken() throws {
        let (model, _) = started(voiceOver: true, guestState: reading([]), interval: .milliseconds(20))
        model.announcer = { _, _, _ in }
        let spoken = RunStartSpeech()
        model.runStartAnnouncer = { text, finished in
            spoken.lines.append(text)
            spoken.finish = finished
        }
        model.followVoiceOver()
        model.alert = AppAlert(title: "Title", message: "Message")
        #expect(model.alertOfferWaits)
        model.voiceOverRunning = { false }
        model.followVoiceOver()
        #expect(!model.session.reader.runStartAnnouncing)
        #expect(!model.alertOfferWaits)
        // An end that comes late changes nothing.
        spoken.finish?(true)
        #expect(!model.alertOfferWaits)
    }

    // MARK: Settings closes over the key bar

    /// A run with VoiceOver on, so that the key bar shows, and Android's screen reader as given. The request
    /// for the Settings key is `session.reader.focusReturn.asking`, which the bar follows.
    private func withTheBar(talkBackOn: Bool) async throws -> (AppModel, StubDriver) {
        let (model, driver) = started(
            voiceOver: true, guestState: reading(talkBackOn ? [talkBack] : []), interval: .milliseconds(20))
        model.announcer = { _, _, _ in }
        // The sentence of the bar's coming up is spoken at once: its hold is not what these tests are about.
        model.runStartAnnouncer = { _, finished in finished(true) }
        model.followVoiceOver()
        try await settle { model.session.reader.state != nil }
        // Where it is off, the person has answered the card that asks about it with Not Now.
        if !talkBackOn { model.declineScreenReaderCard() }
        return (model, driver)
    }

    /// The elements VoiceOver's notices of landings name, as the phone's report them: by their names.
    private final class Elements {
        let settings = Elements.element(KeyBar.Key.settings.label)
        let volume = Elements.element(KeyBar.Key.volume.label)
        let power = Elements.element(KeyBar.Key.power.label)
        let display = Elements.element(ScreenReaderWords.displayLabel)

        static func element(_ label: String) -> NSObject {
            let element = NSObject()
            element.accessibilityLabel = label
            return element
        }
    }

    /// The time a request is given, made the test's: each ask starts one wait, which ends where the test
    /// says that its time has passed. Its `limits` are the asks made, and how long each was given.
    @MainActor private final class AskClock {
        private(set) var limits: [Duration] = []
        private var waits: [CheckedContinuation<Void, Never>?] = []

        func sleep(_ limit: Duration) async {
            let ask = limits.count
            limits.append(limit)
            waits.append(nil)
            await withCheckedContinuation { waits[ask] = $0 }
        }

        /// The time of the `ask`th ask has passed (the wait does not know that it was cancelled).
        func pass(_ ask: Int, sourceLocation: SourceLocation = #_sourceLocation) {
            guard waits.indices.contains(ask) else {
                Issue.record("No wait was started for ask \(ask).", sourceLocation: sourceLocation)
                return
            }
            waits[ask]?.resume()
            waits[ask] = nil
        }
    }

    private func askClock(of model: AppModel) -> AskClock {
        let clock = AskClock()
        model.keyBarAskSleep = { limit in await clock.sleep(limit) }
        return clock
    }

    /// Lets what the model started on the main actor run.
    private func letRun() async {
        for _ in 0..<20 { await Task.yield() }
    }

    /// Settings is opened by the bar's key: VoiceOver lands on the key as it is pressed, the sheet comes
    /// and its task watches the guest.
    private func openSettings(_ model: AppModel, from elements: Elements) async -> Task<Void, Never> {
        model.voiceOverLanded(on: elements.settings)
        model.sessionSettingsOpen = true
        let watcher = Task { await model.watchSettings() }
        while model.session.reader.settingsOpen == 0 { await Task.yield() }
        return watcher
    }

    /// The sheet starts to go, however it closes: its flag goes and its task is cancelled.
    private func closeSettings(_ model: AppModel, _ watcher: Task<Void, Never>) async {
        model.sessionSettingsOpen = false
        watcher.cancel()
        await watcher.value
    }

    /// The whole of a close: the sheet goes and is gone, the bar has named the key, and the wait that the ask
    /// started is under way.
    private func openAndCloseSettings(_ model: AppModel, _ elements: Elements) async {
        let watcher = await openSettings(model, from: elements)
        await closeSettings(model, watcher)
        model.settingsDismissed()
        model.settingsKeyAsked()
        await letRun()
    }

    @Test func settingsClosingOverTheBarAsksForTheSettingsKeyWithOrWithoutTalkBack() async throws {
        for talkBackOn in [true, false] {
            let (model, _) = try await withTheBar(talkBackOn: talkBackOn)
            let clock = askClock(of: model)
            let elements = Elements()
            #expect(model.keyBarShown)
            await openAndCloseSettings(model, elements)
            #expect(model.session.reader.focusReturn.asking, "TalkBack on: \(talkBackOn)")
            #expect(clock.limits == [KeyBarFocusReturn.bound], "the request is given its time from the ask")
            // VoiceOver lands there: the request is done and the display is free again.
            model.voiceOverLanded(on: elements.settings)
            #expect(!model.session.reader.focusReturn.asking)
            #expect(!model.session.reader.focusKeptOnKeyBar)
            await openAndCloseSettings(model, elements)
            #expect(model.session.reader.focusReturn.asking, "TalkBack on: \(talkBackOn)")
            #expect(clock.limits.count == 2, "each close asks once")
        }
    }

    /// The request is made as the sheet is gone and not when the sheet's task ends, which waits for the
    /// guest's answers, and not after a time: it needs neither.
    @Test func theRequestComesWithTheSheetsDismissalAndNotWithTheEndOfItsTask() async throws {
        let (model, _) = try await withTheBar(talkBackOn: false)
        let clock = askClock(of: model)
        let elements = Elements()
        let watcher = await openSettings(model, from: elements)
        #expect(!model.session.reader.focusReturn.asking)
        model.sessionSettingsOpen = false
        #expect(!model.session.reader.focusReturn.asking, "the sheet is still going")
        #expect(model.session.reader.focusKeptOnKeyBar)
        // The display is uncovered with the sheet, whatever the task is still doing, so that the hold is in
        // place before it can take the focus.
        #expect(model.session.reader.settingsOpen == 1, "the task has not ended")
        #expect(model.displayUncovered)
        model.settingsDismissed()
        await letRun()
        #expect(model.session.reader.focusReturn.asking)
        #expect(clock.limits.count == 1)
        watcher.cancel()
        await watcher.value
        #expect(clock.limits.count == 1, "its end asks for nothing")
        #expect(model.session.reader.focusReturn.asking)
    }

    /// Settings' row for Android's accessibility page dismisses the sheet and opens the page in one action.
    /// VoiceOver's focus is for the page, which the display takes: the bar does not ask for the Settings key,
    /// whether the sheet's going comes before the call or after it, and the next close asks as before.
    @Test(arguments: [false, true])
    func theRowThatOpensAndroidsPageAsksForNoSettingsKeyInEitherOrder(_ pageFirst: Bool) async throws {
        let (model, driver) = try await withTheBar(talkBackOn: true)
        let clock = askClock(of: model)
        let elements = Elements()
        let watcher = await openSettings(model, from: elements)
        if pageFirst {
            model.openAccessibilitySettings()
            model.sessionSettingsOpen = false
        } else {
            model.sessionSettingsOpen = false
            model.openAccessibilitySettings()
        }
        #expect(!model.session.reader.focusKeptOnKeyBar, "the display takes the focus where the page opened")
        watcher.cancel()
        await watcher.value
        model.settingsDismissed()
        await letRun()
        try await settle { driver.accessibilitySettingsCalls == 1 }
        #expect(!model.session.reader.focusReturn.asking, "page first: \(pageFirst)")
        #expect(model.displayMayTakeFocus, "page first: \(pageFirst)")
        #expect(model.session.keyBarAskTimer == nil)
        #expect(clock.limits.isEmpty, "no request was made")
        // The next close, which opens no page, asks as before.
        await openAndCloseSettings(model, elements)
        #expect(model.session.reader.focusReturn.asking, "page first: \(pageFirst)")
        #expect(clock.limits == [KeyBarFocusReturn.bound])
    }

    /// The system posts a notice with no element as VoiceOver lets go of the one it had, a few milliseconds
    /// before the notice of the next landing (the phone's log shows one before every landing). It is no landing:
    /// it ends neither the wait for the sheet nor the request, and the key's landing after it ends the request.
    @Test func aNoticeWithNoElementIsNotALandingAndEndsNoRequest() async throws {
        for talkBackOn in [true, false] {
            let (model, _) = try await withTheBar(talkBackOn: talkBackOn)
            let clock = askClock(of: model)
            let elements = Elements()
            let watcher = await openSettings(model, from: elements)
            model.sessionSettingsOpen = false
            // As the sheet goes: the notice with no element, then the system's landing on Android's screen.
            model.voiceOverLanded(on: nil)
            #expect(model.session.reader.focusKeptOnKeyBar, "TalkBack on: \(talkBackOn)")
            model.voiceOverLanded(on: elements.display)
            model.voiceOverLanded(on: nil)
            #expect(model.session.reader.focusKeptOnKeyBar, "the sheet is still going")
            watcher.cancel()
            await watcher.value
            model.settingsDismissed()
            model.settingsKeyAsked()
            await letRun()
            #expect(model.session.reader.focusReturn.asking)
            // The request is under way: the notice with no element comes before the key's landing, and
            // ends nothing.
            model.voiceOverLanded(on: nil)
            #expect(model.session.reader.focusReturn.asking)
            #expect(model.session.reader.focusKeptOnKeyBar)
            // The key itself is where it ends.
            model.voiceOverLanded(on: elements.settings)
            #expect(!model.session.reader.focusReturn.asking)
            #expect(!model.session.reader.focusKeptOnKeyBar)
            #expect(clock.limits.count == 1)
        }
    }

    /// The system's own landing on Android's screen came as the sheet went and was waited out. One on the
    /// display after the ask is not that: a flick that starts from nowhere begins on the first element, the
    /// display. It is the person's, ends the request, and is not answered by another ask.
    @Test func aLandingOnTheDisplayAfterTheAskIsThePersonsAndEndsTheRequest() async throws {
        for talkBackOn in [true, false] {
            let (model, _) = try await withTheBar(talkBackOn: talkBackOn)
            let clock = askClock(of: model)
            let elements = Elements()
            await openAndCloseSettings(model, elements)
            #expect(model.session.reader.focusReturn.asking)
            model.voiceOverLanded(on: elements.display)
            #expect(!model.session.reader.focusReturn.asking, "TalkBack on: \(talkBackOn)")
            #expect(!model.session.reader.focusKeptOnKeyBar)
            #expect(model.session.keyBarAskTimer == nil)
            // And none later, however many landings come.
            model.voiceOverLanded(on: elements.display)
            model.voiceOverLanded(on: elements.display)
            #expect(!model.session.reader.focusReturn.asking)
            #expect(clock.limits.count == 1, "no second ask")
        }
    }

    /// A person who flicks away at once, or touches elsewhere, is not pulled back: any landing that is not
    /// the display's during the sheet's going ends the request, and so does any landing after the ask.
    @Test func aLandingElsewhereEndsTheRequestAndTheHoldAndIsNotAnswered() async throws {
        for landing in [\.power, \.volume, \.settings] as [KeyPath<Elements, NSObject>] {
            let (model, _) = try await withTheBar(talkBackOn: true)
            let clock = askClock(of: model)
            let elements = Elements()
            await openAndCloseSettings(model, elements)
            #expect(model.session.reader.focusReturn.asking)
            #expect(model.session.reader.focusKeptOnKeyBar)
            model.voiceOverLanded(on: elements[keyPath: landing])
            #expect(!model.session.reader.focusReturn.asking, "\(landing)")
            #expect(!model.session.reader.focusKeptOnKeyBar)
            #expect(model.displayMayTakeFocus)
            // The system's own landing later, or the person's touch on Android's screen, is the person's.
            model.voiceOverLanded(on: elements.display)
            #expect(!model.session.reader.focusReturn.asking, "\(landing)")
            #expect(clock.limits.count == 1, "\(landing)")
        }
    }

    /// The system can land on Android's screen or elsewhere between the sheet's going and the bar naming the
    /// key: that landing is not the person's, and the request waits for the next one.
    @Test func aLandingBeforeTheBarHasNamedTheKeyEndsNothing() async throws {
        for talkBackOn in [true, false] {
            let (model, _) = try await withTheBar(talkBackOn: talkBackOn)
            let clock = askClock(of: model)
            let elements = Elements()
            let watcher = await openSettings(model, from: elements)
            await closeSettings(model, watcher)
            model.settingsDismissed()
            for landing in [elements.display, elements.power] {
                model.voiceOverLanded(on: landing)
                #expect(model.session.reader.focusReturn.asking, "TalkBack on: \(talkBackOn)")
                #expect(model.session.reader.focusKeptOnKeyBar)
                #expect(!model.displayMayTakeFocus)
                #expect(model.session.keyBarAskTimer != nil)
            }
            model.settingsKeyAsked()
            model.voiceOverLanded(on: elements.settings)
            #expect(!model.session.reader.focusReturn.asking)
            #expect(model.displayMayTakeFocus)
            await letRun()
            #expect(clock.limits.count == 1)
        }
    }

    /// The person touches another key as soon as the sheet is gone: the request ends with that landing, its
    /// time has nothing left to end, and nothing is left to act at a later change of the layout. Here the
    /// change is Android's screen reader coming on, which sends VoiceOver's focus to the display as it did
    /// before Settings.
    @Test func aTouchOnAnotherKeyAtOnceAfterTheCloseLeavesNothingToActAtALaterLayoutChange() async throws {
        let (model, driver) = try await withTheBar(talkBackOn: false)
        let clock = askClock(of: model)
        let elements = Elements()
        await openAndCloseSettings(model, elements)
        #expect(model.session.reader.focusReturn.asking)
        model.voiceOverLanded(on: nil)
        model.voiceOverLanded(on: elements.volume)
        #expect(!model.session.reader.focusReturn.asking)
        #expect(!model.session.reader.focusKeptOnKeyBar)
        #expect(model.session.keyBarAskTimer == nil)
        // The time it was given passes, as long after as it may: nothing is asked or held.
        clock.pass(0)
        await letRun()
        #expect(model.session.reader.focusReturn.state == .idle)
        // The later change of the layout.
        driver.screenReaderState = reading([talkBack])
        try await settle { model.session.reader.isOn }
        #expect(model.displayMayTakeFocus)
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == true)
        #expect(GuestLayer.accessibility(of: model)?.focusKept == false)
        #expect(!model.session.reader.focusReturn.asking)
        #expect(clock.limits.count == 1)
    }

    /// No landing answers the request: it ends with its time, the display is back in reach and nothing is
    /// asked or held after that, whatever lands.
    @Test func aRequestNoLandingAnsweredEndsWithItsTimeAndLeavesNothingPending() async throws {
        for talkBackOn in [true, false] {
            let (model, _) = try await withTheBar(talkBackOn: talkBackOn)
            let clock = askClock(of: model)
            let elements = Elements()
            await openAndCloseSettings(model, elements)
            #expect(model.session.reader.focusReturn.asking, "TalkBack on: \(talkBackOn)")
            #expect(!model.displayMayTakeFocus)
            #expect(clock.limits == [KeyBarFocusReturn.bound])
            clock.pass(0)
            await letRun()
            #expect(model.session.reader.focusReturn.state == .idle, "TalkBack on: \(talkBackOn)")
            #expect(!model.session.reader.focusReturn.asking)
            #expect(!model.session.reader.focusKeptOnKeyBar)
            #expect(model.displayMayTakeFocus)
            #expect(model.session.keyBarAskTimer == nil)
            // A landing afterwards, the display's or any, is the person's.
            model.voiceOverLanded(on: elements.display)
            model.voiceOverLanded(on: elements.volume)
            #expect(!model.session.reader.focusReturn.asking)
            #expect(clock.limits.count == 1)
        }
    }

    /// The time of a request that a landing ended is not the time of the next one.
    @Test func theTimeOfAnEndedRequestDoesNotEndTheNext() async throws {
        let (model, _) = try await withTheBar(talkBackOn: false)
        let clock = askClock(of: model)
        let elements = Elements()
        await openAndCloseSettings(model, elements)
        model.voiceOverLanded(on: elements.settings)
        #expect(model.session.keyBarAskTimer == nil)
        await openAndCloseSettings(model, elements)
        #expect(model.session.reader.focusReturn.asking)
        #expect(clock.limits.count == 2)
        clock.pass(0)
        await letRun()
        #expect(model.session.reader.focusReturn.asking, "the first request's time, long over, ends nothing")
        clock.pass(1)
        await letRun()
        #expect(!model.session.reader.focusReturn.asking)
        #expect(model.session.reader.focusReturn.state == .idle)
    }

    @Test func theLandingTheSystemMakesAsTheSheetGoesIsWaitedOutAndThenAnswered() async throws {
        let (model, _) = try await withTheBar(talkBackOn: false)
        let clock = askClock(of: model)
        let elements = Elements()
        let watcher = await openSettings(model, from: elements)
        model.sessionSettingsOpen = false
        model.voiceOverLanded(on: elements.display)
        #expect(!model.session.reader.focusReturn.asking, "nothing is asked while the sheet is going")
        #expect(model.session.reader.focusKeptOnKeyBar)
        model.settingsDismissed()
        await letRun()
        #expect(model.session.reader.focusReturn.asking)
        #expect(clock.limits.count == 1)
        watcher.cancel()
        await watcher.value
    }

    /// Only the display's landing is the system's, as the sheet goes; a landing on a key before the sheet is
    /// gone is the person's, who needs nothing asked of the bar.
    @Test func aLandingOnAKeyWhileTheSheetGoesIsThePersonsAndNothingIsAskedAfterIt() async throws {
        for talkBackOn in [true, false] {
            let (model, _) = try await withTheBar(talkBackOn: talkBackOn)
            let clock = askClock(of: model)
            let elements = Elements()
            let watcher = await openSettings(model, from: elements)
            await closeSettings(model, watcher)
            model.voiceOverLanded(on: elements.volume)
            #expect(model.session.reader.focusReturn.state == .idle, "TalkBack on: \(talkBackOn)")
            #expect(!model.session.reader.focusKeptOnKeyBar)
            model.settingsDismissed()
            await letRun()
            #expect(!model.session.reader.focusReturn.asking, "TalkBack on: \(talkBackOn)")
            #expect(clock.limits.isEmpty, "TalkBack on: \(talkBackOn)")
        }
    }

    /// With Android's screen reader on, the display would take VoiceOver's focus as Settings goes, and
    /// the person would land in Android's touch area; it waits while the focus is being taken to the key.
    @Test func theDisplayDoesNotTakeTheFocusFromTheSettingsKeyWhileItIsBeingTakenThere() async throws {
        let (model, _) = try await withTheBar(talkBackOn: true)
        let elements = Elements()
        try await settle { model.session.reader.isOn }
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == true)
        #expect(GuestLayer.accessibility(of: model)?.focusKept == false)
        let watcher = await openSettings(model, from: elements)
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == false, "Settings covers it")
        await closeSettings(model, watcher)
        // The display is uncovered as the sheet goes, and not for the focus: it is kept.
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == true)
        #expect(GuestLayer.accessibility(of: model)?.focusKept == true)
        #expect(!model.displayMayTakeFocus)
        model.settingsDismissed()
        model.settingsKeyAsked()
        #expect(GuestLayer.accessibility(of: model)?.focusKept == true)
        // The person's landing, wherever, ends it, and is no moment for the display to take the focus.
        model.voiceOverLanded(on: elements.power)
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == true)
        #expect(GuestLayer.accessibility(of: model)?.focusKept == false)
        #expect(model.displayMayTakeFocus)
    }

    /// An alert, a card or a busy screen takes the focus itself: the display takes it back as the cover
    /// goes, as it did before Settings, and the request that was under way has no time left to run.
    @Test func somethingThatCoversTheDisplayEndsTheHoldAndTheDisplayTakesTheFocusAsItGoes() async throws {
        let (model, _) = try await withTheBar(talkBackOn: true)
        let clock = askClock(of: model)
        let elements = Elements()
        try await settle { model.session.reader.isOn }
        await openAndCloseSettings(model, elements)
        #expect(model.session.reader.focusKeptOnKeyBar)
        #expect(model.session.reader.focusReturn.asking)
        model.alert = AppAlert(title: "A", message: "B")
        #expect(!model.session.reader.focusKeptOnKeyBar)
        #expect(!model.session.reader.focusReturn.asking)
        #expect(model.session.keyBarAskTimer == nil)
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == false)
        model.alert = nil
        #expect(model.displayMayTakeFocus)
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == true)
        #expect(GuestLayer.accessibility(of: model)?.focusKept == false)
        // Opening Settings again lets it go as well; the next close holds it again.
        await openAndCloseSettings(model, elements)
        #expect(!model.displayMayTakeFocus)
        let reader = model.settingsOpened()
        #expect(!reader.focusKeptOnKeyBar)
        model.settingsClosed(reader)
        #expect(clock.limits.count == 2)
    }

    @Test func voiceOverGoingOffOrTheRunEndingEndsTheHold() async throws {
        let elements = Elements()
        let (off, _) = try await withTheBar(talkBackOn: true)
        await openAndCloseSettings(off, elements)
        #expect(off.session.reader.focusKeptOnKeyBar)
        off.voiceOverRunning = { false }
        off.followVoiceOver()
        #expect(!off.session.reader.focusKeptOnKeyBar)
        #expect(!off.session.reader.focusReturn.asking)
        #expect(off.session.keyBarAskTimer == nil)
        let (ended, _) = try await withTheBar(talkBackOn: true)
        await openAndCloseSettings(ended, elements)
        #expect(ended.session.reader.focusKeptOnKeyBar)
        ended.keyBarRunEnded()
        #expect(!ended.session.reader.focusKeptOnKeyBar)
        #expect(!ended.session.reader.focusReturn.asking)
        #expect(ended.session.keyBarAskTimer == nil)
    }

    @Test func nothingIsAskedOfTheBarWhereItIsNotShownOrSomethingElseHasTheFocus() async throws {
        let elements = Elements()
        // VoiceOver off: no bar.
        let (off, _) = started(voiceOver: false, guestState: reading([talkBack]))
        let offClock = askClock(of: off)
        off.followVoiceOver()
        #expect(!off.keyBarShown)
        await openAndCloseSettings(off, elements)
        #expect(offClock.limits.isEmpty)
        #expect(!off.session.reader.focusReturn.asking)
        #expect(!off.session.reader.focusKeptOnKeyBar)
        // The bar shows, and an alert, a card or a busy screen stands over the display as Settings goes.
        let (alerted, _) = try await withTheBar(talkBackOn: false)
        let alertedClock = askClock(of: alerted)
        let watcher = await openSettings(alerted, from: elements)
        alerted.alert = AppAlert(title: "A", message: "B")
        await closeSettings(alerted, watcher)
        alerted.settingsDismissed()
        #expect(alertedClock.limits.isEmpty)
        #expect(!alerted.session.reader.focusReturn.asking)
        #expect(!alerted.session.reader.focusKeptOnKeyBar)
        let (busy, _) = try await withTheBar(talkBackOn: false)
        let busyClock = askClock(of: busy)
        let busyWatcher = await openSettings(busy, from: elements)
        busy.busy = BusyState(title: "Working", detail: "Detail", progress: 0)
        await closeSettings(busy, busyWatcher)
        busy.settingsDismissed()
        #expect(busyClock.limits.isEmpty)
        #expect(!busy.session.reader.focusReturn.asking)
        #expect(!busy.session.reader.focusKeptOnKeyBar)
        // The card that asks about Android's screen reader rises as the task ends and takes the focus.
        let (asking, _) = try await withTheBar(talkBackOn: false)
        let askingClock = askClock(of: asking)
        asking.session.reader.declined = false
        await openAndCloseSettings(asking, elements)
        #expect(asking.session.reader.card == .ask)
        #expect(!asking.session.reader.focusKeptOnKeyBar, "the card covers the display")
        #expect(!asking.session.reader.focusReturn.asking)
        #expect(asking.session.keyBarAskTimer == nil)
        asking.settingsDismissed()
        #expect(!asking.session.reader.focusReturn.asking)
        #expect(askingClock.limits.count <= 1)
    }

    /// The sheet's close with the run's sentence still being spoken asks nothing: its focus would cut it.
    @Test func aCloseWhileTheRunsSentenceIsBeingSpokenAsksNothing() async throws {
        let (model, _) = try await withTheBar(talkBackOn: false)
        let clock = askClock(of: model)
        let elements = Elements()
        let watcher = await openSettings(model, from: elements)
        model.session.reader.runStartAnnouncing = true
        await closeSettings(model, watcher)
        model.settingsDismissed()
        #expect(clock.limits.isEmpty)
        #expect(!model.session.reader.focusReturn.asking)
        #expect(!model.session.reader.focusKeptOnKeyBar)
    }

    /// After the person has moved the focus, Android's own screen reader coming on is told the way it was
    /// before Settings: the display takes the focus as it appears (the hold ended with the landing).
    @Test func afterTheHoldEndedTalkBackComingOnTakesTheFocusToTheDisplayAgain() async throws {
        let (model, driver) = try await withTheBar(talkBackOn: false)
        let elements = Elements()
        await openAndCloseSettings(model, elements)
        #expect(!model.displayMayTakeFocus)
        model.voiceOverLanded(on: elements.settings)
        driver.screenReaderState = reading([talkBack])
        try await settle { model.session.reader.isOn }
        #expect(model.displayMayTakeFocus)
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == true)
        #expect(GuestLayer.accessibility(of: model)?.focusKept == false)
    }

    // MARK: The Volume key's correction

    /// Android's volume, which answers the key bar's read of it, after the answer is let go.
    private actor LevelShell: GuestShell {
        var level = 9
        private(set) var holds = false
        /// Android does not carry the steps out, and says so by the level it reads.
        var ignoresSteps = false
        func set(level: Int) { self.level = level }
        func set(holds: Bool) { self.holds = holds }
        func set(ignoresSteps: Bool) { self.ignoresSteps = ignoresSteps }
        func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
            while holds { try await Task.sleep(for: .milliseconds(5)) }
            var text = ""
            for part in command.split(separator: ";").map({ $0.trimmingCharacters(in: .whitespaces) }) {
                if part.hasSuffix("RAISE"), !ignoresSteps { level = min(15, level + 1) }
                if part.hasSuffix("LOWER"), !ignoresSteps { level = max(0, level - 1) }
                if part == VolumeLevel.readCommand { text = "volume is \(level) in range [0..15]\n" }
            }
            return GuestShellOutput(text: text, exitCode: 0)
        }
    }

    /// The real level is said after VoiceOver's own words for the key, and only while the focus is on the key:
    /// on another it would be taken for that key's words.
    @Test func aLevelReadAsVoiceOverLandedOnVolumeIsSaidOnlyWhileTheFocusIsStillThere() async throws {
        let (model, _) = try await withTheBar(talkBackOn: false)
        let shell = LevelShell()
        model.guestShellStandIn = shell
        let said = listen(to: model)
        let elements = Elements()
        let volume = try #require(model.keyBarVolumeChannel())
        // The first read, as the bar appears: the key's value carries it, and nothing is said.
        volume.refresh()
        try await settle { volume.shown?.level == 9 }
        #expect(said.lines.isEmpty)
        // Android's level changed; VoiceOver lands on Volume and the read is on its way when the focus moves on.
        await shell.set(level: 3)
        await shell.set(holds: true)
        model.voiceOverLanded(on: elements.volume)
        volume.refresh()
        model.voiceOverLanded(on: elements.power)
        await shell.set(holds: false)
        try await settle { volume.shown?.level == 3 }
        for _ in 0..<20 { await Task.yield() }
        #expect(said.lines.isEmpty, "the level is said of Power: \(said.lines)")
        // Where the focus stays, the real level follows the key's own words.
        await shell.set(level: 4)
        model.voiceOverLanded(on: elements.volume)
        volume.refresh()
        try await settle { volume.shown?.level == 4 }
        try await settle { !said.lines.isEmpty }
        #expect(said.lines == [KeyBarWords.volumeValue(4.0 / 15)])
        #expect(said.queued == [true])
    }

    /// A swipe is made on the key: where Android did not carry it out, the level it has is said, the key's
    /// own value having been the one the swipe would have made.
    @Test func theLevelThatAndroidKeptAfterASwipeIsSaidWhileTheFocusIsOnVolume() async throws {
        for onVolume in [true, false] {
            let (model, _) = try await withTheBar(talkBackOn: false)
            let shell = LevelShell()
            model.guestShellStandIn = shell
            let said = listen(to: model)
            let volume = try #require(model.keyBarVolumeChannel())
            volume.refresh()
            try await settle { volume.shown?.level == 9 }
            said.lines.removeAll()
            await shell.set(ignoresSteps: true)
            model.session.keyBarFocusOnVolume = onVolume
            volume.step(up: true)
            if onVolume {
                try await settle { !said.lines.isEmpty }
            } else {
                try await Task.sleep(for: .milliseconds(300))
            }
            #expect(said.lines == (onVolume ? [KeyBarWords.volumeValue(9.0 / 15)] : []), "on Volume: \(onVolume)")
        }
    }

    @Test func theDisplayAsksForFocusOnlyWhileTheScreenReaderIsOnAndNothingCoversIt() async throws {
        let (model, driver) = started(voiceOver: true, interval: .milliseconds(20))
        try await settle { model.session.reader.state != nil }
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == false)
        driver.screenReaderState = reading([talkBack])
        try await settle { model.session.reader.isOn }
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == true)
        model.session.reader.runStartAnnouncing = true
        #expect(GuestLayer.accessibility(of: model)?.takesFocus == false)
    }

    /// The hint VoiceOver reads on the direct-touch display ends with the way
    /// back, naming the edge the side keys are on.
    @Test func theHintOnTheDirectTouchDisplayEndsWithTheWayBack() async throws {
        let (model, _) = started(guestState: reading([talkBack]))
        model.session.keysEdge = .right
        _ = await read(model)
        let right = try #require(GuestLayer.accessibility(of: model)?.hint)
        #expect(right.hasSuffix(ScreenReaderWords.wayBack(.right)))
        #expect(right.hasPrefix(ScreenReaderWords.displayHintDirect))
        model.session.keysEdge = .left
        let left = try #require(GuestLayer.accessibility(of: model)?.hint)
        #expect(left.hasSuffix(ScreenReaderWords.wayBack(.left)))
        #expect(left != right)
        model.session.keysEdge = nil
        #expect(GuestLayer.accessibility(of: model)?.hint?.hasSuffix(ScreenReaderWords.wayBack(nil)) == true)
    }

    // MARK: Nothing turns on by itself

    @Test func aFirstStartUnderVoiceOverAsksAndTurnsNothingOn() async throws {
        let (model, driver) = started(plan: .firstStart, voiceOver: true)
        try await settle { model.session.reader.card == .ask }
        try await Task.sleep(for: .milliseconds(100))
        #expect(model.session.reader.card == .ask)
        #expect(driver.screenReaderChanges.isEmpty)
        #expect(!model.session.reader.isOn)
    }

    @Test func aFirstStartWithoutVoiceOverShowsNoCardAndLeavesItOff() async throws {
        let (model, driver) = started(plan: .firstStart, voiceOver: false)
        #expect(await read(model) == .off)
        #expect(model.session.reader.card == nil)
        #expect(driver.screenReaderChanges.isEmpty)
    }

    @Test func theCardsTurnOnTurnsItOnAndGoes() async throws {
        let (model, driver) = started(voiceOver: true)
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
        #expect(model.session.reader.card == nil)
    }

    @Test func aTurnOnThatFailsKeepsTheCardWithTheReason() async throws {
        let (model, driver) = started(voiceOver: true)
        try await settle { model.session.reader.card == .ask }
        let reason = "The virtual machine couldn\u{2019}t change Android\u{2019}s screen reader."
        driver.screenReaderError = AdbFailure(message: reason)
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.cardFailure != nil }
        #expect(model.session.reader.card == .ask)
        #expect(model.session.reader.cardFailure == reason)
        // Try Again, once the cause is gone.
        driver.screenReaderError = nil
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.isOn }
        #expect(model.session.reader.card == nil)
        #expect(model.session.reader.cardFailure == nil)
    }

    @Test func notNowKeepsTheCardAwayForTheRestOfTheSession() async throws {
        let (model, driver) = started(voiceOver: true, interval: .milliseconds(20))
        try await settle { model.session.reader.card == .ask }
        model.declineScreenReaderCard()
        #expect(model.session.reader.card == nil)
        let reads = driver.screenReaderReads
        try await settle { driver.screenReaderReads > reads + 2 }
        #expect(model.session.reader.card == nil)
        #expect(driver.screenReaderChanges.isEmpty)
        // A new session asks again.
        model.powerOff()
        #expect(!model.session.reader.declined)
    }

    @Test func noCardWhereTheScreenReaderIsAlreadyOn() async throws {
        let (model, _) = started(voiceOver: true, guestState: reading([talkBack]))
        try await settle { model.session.reader.isOn }
        try await Task.sleep(for: .milliseconds(50))
        #expect(model.session.reader.card == nil)
    }

    @Test func aSystemWithoutOneIsToldOnceAndNeverAskedToTurnItOn() async throws {
        let (model, driver) = started(
            voiceOver: true, guestState: ScreenReaderState(installedService: nil, enabledServices: []),
            interval: .milliseconds(20))
        try await settle { model.session.reader.card == .unavailable }
        model.dismissScreenReaderCard()
        let reads = driver.screenReaderReads
        try await settle { driver.screenReaderReads > reads + 2 }
        #expect(model.session.reader.card == nil)
        #expect(driver.screenReaderChanges.isEmpty)
    }

    @Test func theCardDoesNotRiseOverSettings() async throws {
        let (model, _) = started(voiceOver: true, interval: .milliseconds(20))
        let reader = model.settingsOpened()
        try await Task.sleep(for: .milliseconds(150))
        #expect(model.session.reader.state != nil)
        #expect(model.session.reader.card == nil)
        model.settingsClosed(reader)
        #expect(model.session.reader.card == .ask)
    }

    @Test func theCardGoesWhenVoiceOverTurnsOff() async throws {
        let (model, driver) = started(voiceOver: true)
        try await settle { model.session.reader.card == .ask }
        var running = false
        model.voiceOverRunning = { running }
        model.voiceOverStatusChanged()
        #expect(model.session.reader.card == nil)
        #expect(model.session.reader.watcher == nil)
        #expect(driver.screenReaderChanges.isEmpty)
        // And back on: the loop reads again and the card follows.
        running = true
        model.voiceOverStatusChanged()
        #expect(model.session.reader.watcher != nil)
        try await settle { model.session.reader.card == .ask }
        #expect(model.session.reader.card == .ask)
    }

    // MARK: The way back

    @Test func theWayBackNamesTheEdgeTheKeysAreOn() {
        let right = ScreenReaderWords.wayBack(.right)
        let left = ScreenReaderWords.wayBack(.left)
        let none = ScreenReaderWords.wayBack(nil)
        #expect(Set([right, left, none]).count == 3)
        #expect(right.contains("right") && left.contains("left") && !none.contains("edge"))
        // The announcement says it too; the footer under the switch does not.
        #expect(ScreenReaderWords.announcement(on: true, edge: .left).hasSuffix(left))
        #expect(!ScreenReaderWords.footer.contains("side keys"))
        #expect(
            ScreenReaderWords.announcement(on: false, edge: .left)
                == ScreenReaderWords.announcement(on: false, edge: .right))
    }

    // MARK: What VoiceOver is told

    @Test func turningItOnSaysSoOnceWithTheWayBackAndTurningItOffSaysSoOnce() async throws {
        let (model, _) = started(voiceOver: true)
        let said = listen(to: model)
        model.session.keysEdge = .right
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.isOn }
        #expect(said.lines == [ScreenReaderWords.announcement(on: true, edge: .right)])
        #expect(said.lines.first?.hasSuffix(ScreenReaderWords.wayBack(.right)) == true)
        // The loop reads on and finds it on: nothing more is said.
        try await Task.sleep(for: .milliseconds(100))
        #expect(said.lines.count == 1)
        model.setScreenReader(false)
        try await settle { said.lines.count > 1 }
        #expect(!model.session.reader.isOn && model.session.reader.changing == nil)
        #expect(
            said.lines == [
                ScreenReaderWords.announcement(on: true, edge: .right),
                ScreenReaderWords.announcement(on: false, edge: .right),
            ])
    }

    @Test func aChangeThatFailsSaysSoOnce() async throws {
        let (model, driver) = started(voiceOver: true)
        let said = listen(to: model)
        try await settle { model.session.reader.card == .ask }
        let reason = "The virtual machine couldn\u{2019}t change Android\u{2019}s screen reader."
        driver.screenReaderError = AdbFailure(message: reason)
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.cardFailure != nil }
        try await Task.sleep(for: .milliseconds(50))
        // The notice went before the change that failed.
        #expect(said.lines.dropFirst() == [ScreenReaderWords.changeFailure(turningOn: true, reason: reason)])
    }

    @Test func theCardsTurnOnNeverDoesNothingSilently() async throws {
        let (model, driver) = started(voiceOver: true)
        let said = listen(to: model)
        try await settle { model.session.reader.card == .ask }
        // A transfer holds the channel: the card says so in Settings' words.
        model.busy = BusyState(title: "Working", detail: "Detail", progress: 0)
        model.turnOnScreenReaderFromCard()
        #expect(model.session.reader.cardFailure == ScreenReaderWords.waitsForTransfer)
        #expect(
            said.lines == [ScreenReaderWords.changeFailure(turningOn: true, reason: ScreenReaderWords.waitsForTransfer)]
        )
        model.busy = nil
        // The last read got no answer: it says so and reads again.
        driver.screenReaderState = nil
        await model.refreshScreenReader()
        #expect(model.session.reader.state == nil)
        let reads = driver.screenReaderReads
        said.lines.removeAll()
        driver.screenReaderState = reading([])
        model.turnOnScreenReaderFromCard()
        #expect(model.session.reader.cardFailure == ScreenReaderWords.couldntCheck)
        #expect(
            said.lines == [ScreenReaderWords.changeFailure(turningOn: true, reason: ScreenReaderWords.couldntCheck)])
        try await settle { driver.screenReaderReads > reads }
        #expect(driver.screenReaderChanges.isEmpty)
        // The read answered: the note goes, and the next press turns it on.
        try await settle { model.session.reader.state != nil }
        #expect(model.session.reader.cardFailure == nil)
        driver.screenReaderChangeDelay = .milliseconds(300)
        said.lines.removeAll()
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.changing == true && driver.screenReaderChanges.count == 1 }
        // A press while the change runs says "Turning on…" and starts no second change.
        model.turnOnScreenReaderFromCard()
        model.turnOnScreenReaderFromCard()
        #expect(said.lines.dropFirst() == [ScreenReaderWords.turningOn, ScreenReaderWords.turningOn])
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
        try await settle { model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
    }

    // MARK: One voice at a time

    /// The notice is spoken before the reader is turned on, and to its end: Android's reader starts to speak a few
    /// seconds after the change.
    @Test func theReaderIsTurnedOnOnceTheNoticeHasBeenSpoken() async throws {
        let (model, driver) = started(voiceOver: true)
        let said = listen(to: model)
        let spoken = handOver(of: model)
        model.session.keysEdge = .right
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { !spoken.lines.isEmpty }
        try await Task.sleep(for: .milliseconds(150))
        #expect(spoken.lines == [ScreenReaderWords.announcement(on: true, edge: .right)])
        #expect(driver.screenReaderChanges.isEmpty)
        #expect(model.session.reader.changing == true)
        #expect(model.session.reader.card == .ask)
        spoken.finish?(true)
        try await settle { model.session.reader.isOn && model.session.reader.changing == nil }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
        #expect(model.session.reader.card == nil)
        // Said once: neither the change's end nor a later read says it again.
        await model.refreshScreenReader()
        #expect(spoken.lines.count == 1)
        #expect(said.lines.isEmpty)
    }

    @Test func theReaderIsTurnedOnAfterTheBoundWhereNoEndComes() async throws {
        let (model, driver) = started(voiceOver: true)
        let spoken = handOver(of: model)
        model.handOverBound = .milliseconds(500)
        try await settle { model.session.reader.card == .ask }
        let pressed = ContinuousClock.now
        model.turnOnScreenReaderFromCard()
        try await settle { !driver.screenReaderChanges.isEmpty }
        #expect(ContinuousClock.now - pressed >= .milliseconds(500))
        try await settle { model.session.reader.isOn && model.session.reader.changing == nil }
        // An end that comes late changes nothing.
        spoken.finish?(true)
        try await Task.sleep(for: .milliseconds(50))
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
        #expect(spoken.lines.count == 1)
    }

    /// Nothing is being spoken any more: VoiceOver dropped the notice, or was turned off.
    @Test(arguments: [true, false])
    func aNoticeThatIsNotSpokenToItsEndLetsTheReaderBeTurnedOnAtOnce(_ voiceOverEnds: Bool) async throws {
        let (model, driver) = started(voiceOver: true)
        let spoken = handOver(of: model)
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { !spoken.lines.isEmpty }
        try await Task.sleep(for: .milliseconds(50))
        #expect(driver.screenReaderChanges.isEmpty)
        if voiceOverEnds {
            model.voiceOverRunning = { false }
            model.voiceOverStatusChanged()
        } else {
            spoken.finish?(false)
        }
        try await settle { model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
    }

    @Test func aRunThatEndsWhileTheNoticeIsSpokenTurnsNothingOn() async throws {
        let (model, driver) = started(voiceOver: true)
        let spoken = handOver(of: model)
        try await settle { model.session.reader.card == .ask }
        let old = model.session.reader
        model.turnOnScreenReaderFromCard()
        try await settle { !spoken.lines.isEmpty }
        model.powerOff()
        #expect(old.outstandingOperations == 0)
        spoken.finish?(true)
        try await Task.sleep(for: .milliseconds(100))
        #expect(driver.screenReaderChanges.isEmpty)
    }

    /// The press found the channel free; what took it meanwhile is not waited for, and the person is told.
    @Test func aTransferThatBeginsWhileTheNoticeIsSpokenLeavesTheReaderOffAndSaysWhy() async throws {
        let (model, driver) = started(voiceOver: true)
        let said = listen(to: model)
        let spoken = handOver(of: model)
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { !spoken.lines.isEmpty }
        model.busy = BusyState(title: "Working", detail: "Detail", progress: 0)
        spoken.finish?(true)
        try await settle { model.session.reader.changing == nil }
        #expect(driver.screenReaderChanges.isEmpty)
        #expect(model.session.reader.cardFailure == ScreenReaderWords.waitsForTransfer)
        #expect(
            said.lines == [ScreenReaderWords.changeFailure(turningOn: true, reason: ScreenReaderWords.waitsForTransfer)]
        )
    }

    @Test func withoutVoiceOverAChangeWaitsForNoWords() async throws {
        let (model, driver) = started(voiceOver: false)
        // Nor for the hand-over: a wait of it would outlast what this test waits.
        model.handOverWait = .seconds(30)
        let spoken = handOver(of: model)
        _ = await read(model)
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.isOn }
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && !model.session.reader.isOn }
        #expect(driver.screenReaderChanges.map(\.on) == [true, false])
        #expect(spoken.lines.isEmpty)
    }

    /// VoiceOver's action says first that the change is under way: each of its words waits for those before it, and
    /// the change for them all.
    @Test func voiceOversActionSpeaksToItsEndBeforeEitherChange() async throws {
        let (model, driver) = started(voiceOver: true, guestState: guestWith([]))
        model.followVoiceOver()
        let said = listen(to: model)
        let spoken = handOver(of: model)
        _ = await read(model)
        model.switchScreenReaderFromAction(true)
        try await settle { !spoken.lines.isEmpty }
        try await Task.sleep(for: .milliseconds(50))
        #expect(spoken.lines == [ScreenReaderWords.turningOn])
        #expect(driver.screenReaderChanges.isEmpty)
        spoken.finish?(true)
        try await settle { spoken.lines.count == 2 }
        try await Task.sleep(for: .milliseconds(50))
        #expect(spoken.lines.last == ScreenReaderWords.announcement(on: true, edge: model.session.keysEdge))
        #expect(driver.screenReaderChanges.isEmpty)
        spoken.finish?(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.isOn }
        model.switchScreenReaderFromAction(false)
        try await settle { spoken.lines.count == 3 }
        try await Task.sleep(for: .milliseconds(50))
        #expect(spoken.lines.last == ScreenReaderWords.turningOff)
        #expect(driver.screenReaderChanges.map(\.on) == [true])
        spoken.finish?(true)
        try await settle { !said.lines.isEmpty }
        #expect(driver.screenReaderChanges.map(\.on) == [true, false])
        #expect(said.lines == [ScreenReaderWords.announcement(on: false, edge: model.session.keysEdge)])
        #expect(spoken.lines.count == 3)
        // Off again so soon, the display says so.
        #expect(GuestLayer.accessibility(of: model)?.value == ScreenReaderWords.displayValue(model.session.reader))
    }

    /// Android's reader says that it is off as it goes: VoiceOver says so after it, unless the reader is on again.
    @Test func thatTheReaderIsOffIsSaidAfterItsLastWords() async throws {
        let (model, _) = started(voiceOver: true, guestState: reading([talkBack]))
        model.handBackPause = .milliseconds(300)
        try await settle { model.session.reader.isOn }
        let said = listen(to: model)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && !model.session.reader.isOn }
        #expect(said.lines.isEmpty)
        let off = ScreenReaderWords.announcement(on: false, edge: model.session.keysEdge)
        try await settle { !said.lines.isEmpty }
        #expect(said.lines == [off])
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.isOn }
        said.lines = []
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && !model.session.reader.isOn }
        model.setScreenReader(true)
        try await Task.sleep(for: .milliseconds(500))
        #expect(!said.lines.contains(off))
    }

    /// As the reader comes on VoiceOver lands on the display: it says the display's name alone there, for as long as
    /// Android's reader takes to begin, where it has just spoken the state and the way back.
    @Test func afterTheNoticeTheDisplaySaysItsNameAloneForAWhile() async throws {
        let (model, _) = started(voiceOver: true)
        let spoken = handOver(of: model)
        model.handOverQuiet = .milliseconds(400)
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { !spoken.lines.isEmpty }
        spoken.finish?(true)
        try await settle { model.session.reader.isOn }
        let landing = try #require(GuestLayer.accessibility(of: model))
        #expect(landing.directTouch && landing.takesFocus)
        #expect(landing.label == ScreenReaderWords.displayLabel)
        #expect(landing.value == nil)
        #expect(landing.hint == nil)
        try await settle { GuestLayer.accessibility(of: model)?.value != nil }
        #expect(GuestLayer.accessibility(of: model)?.value == ScreenReaderWords.displayValue(model.session.reader))
        #expect(
            GuestLayer.accessibility(of: model)?.hint?.hasSuffix(ScreenReaderWords.wayBack(model.session.keysEdge))
                == true)
    }

    /// A notice that was cut off, or whose end never came, may not have been heard: the display says it all.
    @Test func whereTheNoticeWasNotSpokenToItsEndTheDisplayCarriesTheWayBackAtOnce() async throws {
        let (model, _) = started(voiceOver: true)
        let spoken = handOver(of: model)
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { !spoken.lines.isEmpty }
        spoken.finish?(false)
        try await settle { model.session.reader.isOn }
        let landing = try #require(GuestLayer.accessibility(of: model))
        #expect(landing.value == ScreenReaderWords.displayValue(model.session.reader))
        #expect(landing.hint?.hasSuffix(ScreenReaderWords.wayBack(model.session.keysEdge)) == true)
    }

    // MARK: The hand-over

    /// What Android's display is told of itself for VoiceOver now.
    private func display(of model: AppModel) throws -> GuestDisplayAccessibility {
        try #require(GuestLayer.accessibility(of: model))
    }

    /// Turn On on the card under VoiceOver, with the notice spoken at once, up to where the display is the touch area
    /// and the change waits `wait`.
    private func handingOver(wait: Duration) async throws -> (AppModel, StubDriver) {
        let (model, driver) = started(voiceOver: true)
        model.handOverWait = wait
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.handingOver }
        return (model, driver)
    }

    /// The notice, to its end; then the display is the touch area and takes no touch for Android; then, the wait after,
    /// the reader is turned on. A notice whose end is not reported is handed over the same way.
    @Test(arguments: [true, false])
    func theDisplayIsTheTouchAreaForAWhileBeforeTheReaderIsTurnedOn(_ heard: Bool) async throws {
        let (model, driver) = started(voiceOver: true)
        model.followVoiceOver()
        let spoken = handOver(of: model)
        model.handOverWait = .milliseconds(500)
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { !spoken.lines.isEmpty }
        // While VoiceOver speaks, nothing of the display changes.
        #expect(try !display(of: model).directTouch && !display(of: model).holdsTouches)
        #expect(!model.session.reader.handingOver && model.session.reader.card == .ask)
        let spokenAt = ContinuousClock.now
        spoken.finish?(heard)
        try await settle { model.session.reader.handingOver }
        #expect(driver.screenReaderChanges.isEmpty)
        #expect(model.session.reader.card == nil)
        let area = try display(of: model)
        #expect(area.directTouch && area.holdsTouches && area.takesFocus)
        #expect(area.label == ScreenReaderWords.displayLabel)
        #expect(area.value == nil && area.hint == nil && area.actionName == nil)
        #expect(model.screenReaderRow == .switching(turningOn: true))
        #expect(!model.screenReaderCanChange)
        // Pressed again, on the switch, on the card or with VoiceOver's action: no second change begins.
        model.setScreenReader(true)
        model.setScreenReader(false)
        model.switchScreenReaderFromAction(true)
        model.turnOnScreenReaderFromCard()
        try await settle { !driver.screenReaderChanges.isEmpty }
        #expect(ContinuousClock.now - spokenAt >= .milliseconds(500))
        try await settle { model.session.reader.isOn && model.session.reader.changing == nil }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
        let on = try display(of: model)
        #expect(on.directTouch && !on.holdsTouches)
        #expect(!model.session.reader.handingOver && model.session.reader.card == nil)
    }

    @Test(arguments: RunsEnd.allCases)
    func aRunThatEndsInTheWaitTurnsNothingOn(_ how: RunsEnd) async throws {
        let (model, driver) = try await handingOver(wait: .seconds(30))
        let said = listen(to: model)
        let old = model.session.reader
        end(model, how)
        #expect(old.outstandingOperations == 0 && !old.handingOver)
        try await Task.sleep(for: .milliseconds(100))
        #expect(driver.screenReaderChanges.isEmpty)
        #expect(!model.session.reader.handingOver)
        expectNothingCarriedOver(model, said)
    }

    /// The person was told that Android's reader is on: VoiceOver turned off ends the wait, and the reader is turned
    /// on, at once where the system says so, else as the wait ends.
    @Test(arguments: [true, false])
    func voiceOverTurnedOffInTheWaitEndsItAndTheReaderIsTurnedOn(_ told: Bool) async throws {
        let (model, driver) = try await handingOver(wait: told ? .seconds(30) : .milliseconds(300))
        let said = listen(to: model)
        model.voiceOverRunning = { false }
        if told { model.voiceOverStatusChanged() }
        try await settle { model.session.reader.isOn && model.session.reader.changing == nil }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
        let reader = model.session.reader
        #expect(!reader.handingOver && reader.card == nil && reader.failure == nil && !reader.declined)
        #expect(said.lines.isEmpty)
    }

    /// The display takes no touch for Android in the wait only: with VoiceOver off it takes them while Android is
    /// still being asked.
    @Test func voiceOverTurnedOffInTheWaitEndsTheTouchBlockWithIt() async throws {
        let (model, driver) = try await handingOver(wait: .seconds(30))
        driver.screenReaderChangeDelay = .milliseconds(500)
        #expect(try display(of: model).holdsTouches)
        model.voiceOverRunning = { false }
        model.voiceOverStatusChanged()
        try await settle { !model.session.reader.handingOver }
        #expect(model.session.reader.changing == true)
        #expect(try !display(of: model).holdsTouches && !display(of: model).directTouch)
        try await settle { model.session.reader.isOn && model.session.reader.changing == nil }
    }

    @Test func aChangeThatFailsAfterTheWaitGivesBackTheCardAndTheDisplay() async throws {
        let (model, driver) = try await handingOver(wait: .milliseconds(200))
        #expect(model.session.reader.card == nil)
        let reason = "The virtual machine couldn\u{2019}t change Android\u{2019}s screen reader."
        driver.screenReaderError = AdbFailure(message: reason)
        try await settle { model.session.reader.changing == nil }
        let reader = model.session.reader
        #expect(reader.card == .ask && reader.cardFailure == reason && !reader.handingOver)
        let after = try display(of: model)
        #expect(!after.directTouch && !after.holdsTouches && !after.takesFocus)
    }

    @Test func aTransferThatBeginsInTheWaitLeavesTheReaderOffAndSaysWhy() async throws {
        let (model, driver) = try await handingOver(wait: .milliseconds(200))
        model.busy = BusyState(title: "Working", detail: "Detail", progress: 0)
        try await settle { model.session.reader.changing == nil }
        #expect(driver.screenReaderChanges.isEmpty)
        #expect(model.session.reader.card == .ask)
        #expect(model.session.reader.cardFailure == ScreenReaderWords.waitsForTransfer)
        #expect(!model.session.reader.handingOver)
    }

    @Test func aReaderThatIsGoneLeavesTheCardAskingAboutTalkBackAfterTheWait() async throws {
        let (model, driver) = started(voiceOver: true)
        model.handOverWait = .milliseconds(100)
        driver.screenReaderUninstalled = ["com.example.reader"]
        model.guest?.screenReader.lastReaders = [other]
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { !driver.screenReaderChanges.isEmpty && model.session.reader.changing == nil }
        #expect(model.session.reader.card == .ask && !model.session.reader.handingOver)
        #expect(model.screenReaderChoices.lastReaders.isEmpty)
        #expect(try !display(of: model).directTouch)
    }

    /// The display is the touch area while the reader is on: turning it off hands nothing over.
    @Test func turningItOffWaitsForNoHandOver() async throws {
        let (model, driver) = started(voiceOver: true, guestState: reading([talkBack]))
        model.handOverWait = .seconds(30)
        try await settle { model.session.reader.isOn }
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && !model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: false, service: talkBack)])
    }

    // MARK: Other apps' audio under VoiceOver

    /// Playback mixes while VoiceOver runs and Android's reader is on or being turned on: told as the display becomes
    /// the touch area, after the notice, and before the reader is turned on.
    @Test func theMixIsToldAfterTheNoticeAndBeforeTheReaderIsTurnedOn() async throws {
        let (model, driver) = started(voiceOver: true)
        let spoken = handOver(of: model)
        model.handOverWait = .milliseconds(200)
        var told: [(mix: AudioOutputMix, handingOver: Bool, changes: Int)] = []
        driver.onOutputMix = { told.append(($0, model.session.reader.handingOver, driver.screenReaderChanges.count)) }
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { !spoken.lines.isEmpty }
        #expect(told.isEmpty)
        spoken.finish?(true)
        try await settle { model.session.reader.isOn && model.session.reader.changing == nil }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
        #expect(told.map(\.mix) == [.on])
        #expect(told.first?.handingOver == true && told.first?.changes == 0)
    }

    @Test(arguments: RunsEnd.allCases)
    func aRunThatEndsInTheWaitStopsTheMixing(_ how: RunsEnd) async throws {
        let (model, driver) = try await handingOver(wait: .seconds(30))
        #expect(driver.outputMixes == [.on])
        end(model, how)
        #expect(driver.outputMixes == [.on, .off])
    }

    @Test func aChangeThatFailsAfterTheWaitStopsTheMixing() async throws {
        let (model, driver) = try await handingOver(wait: .milliseconds(200))
        driver.screenReaderError = AdbFailure(message: "The command failed.")
        try await settle { model.session.reader.changing == nil }
        #expect(driver.outputMixes == [.on, .off])
    }

    /// Without VoiceOver there is no new start to spare it, so the mixing ends at once.
    @Test func voiceOverTurnedOffInTheWaitStopsTheMixingAtOnce() async throws {
        let (model, driver) = try await handingOver(wait: .seconds(30))
        model.voiceOverRunning = { false }
        model.voiceOverStatusChanged()
        #expect(driver.outputMixes == [.on, .offNow])
        try await settle { model.session.reader.isOn && model.session.reader.changing == nil }
        #expect(driver.outputMixes == [.on, .offNow])
    }

    @Test func theMixEndsAsTheReaderOrVoiceOverGoesOff() async throws {
        let (model, driver) = started(voiceOver: true, guestState: reading([talkBack]))
        var running = true
        model.voiceOverRunning = { running }
        try await settle { driver.outputMixes == [.on] }
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && !model.session.reader.isOn }
        #expect(driver.outputMixes == [.on, .off])
        model.setScreenReader(true)
        try await settle { model.session.reader.isOn && model.session.reader.changing == nil }
        #expect(driver.outputMixes == [.on, .off, .on])
        running = false
        model.voiceOverStatusChanged()
        #expect(driver.outputMixes == [.on, .off, .on, .offNow])
    }

    /// The reader turned off leaves the mixing to end with the output's next start; VoiceOver turned off after it
    /// ends it at once.
    @Test func voiceOverTurnedOffAfterTheReaderEndsTheMixingAtOnce() async throws {
        let (model, driver) = started(voiceOver: true, guestState: reading([talkBack]))
        var running = true
        model.voiceOverRunning = { running }
        try await settle { driver.outputMixes == [.on] }
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && !model.session.reader.isOn }
        running = false
        model.voiceOverStatusChanged()
        #expect(driver.outputMixes == [.on, .off, .offNow])
    }

    /// While Android plays media nothing mixes, and what mixed stops at once.
    @Test func androidsMediaStopsTheMixingAtOnce() async throws {
        let (model, driver) = started(voiceOver: true, guestState: reading([talkBack]))
        try await settle { driver.outputMixes == [.on] }
        driver.androidMediaPlays = true
        model.updateOutputMix()
        #expect(driver.outputMixes == [.on, .offNow])
        driver.androidMediaPlays = false
        model.updateOutputMix()
        #expect(driver.outputMixes == [.on, .offNow, .on])
    }

    @Test func aTurnOnWhileAndroidPlaysMediaNeverMixes() async throws {
        let (model, driver) = started(voiceOver: true)
        driver.androidMediaPlays = true
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.isOn && model.session.reader.changing == nil }
        #expect(!driver.outputMixes.contains(.on))
    }

    /// With one of the two readers alone nothing is told of the mix.
    @Test(arguments: [true, false])
    func oneReaderAloneMixesNothing(_ voiceOver: Bool) async throws {
        let (model, driver) = started(voiceOver: voiceOver, guestState: voiceOver ? nil : reading([talkBack]))
        await model.refreshScreenReader()
        #expect(model.session.reader.isOn != voiceOver)
        #expect(driver.outputMixes.isEmpty)
    }

    // MARK: A start where the screen reader is on already

    /// Where the display is about to take VoiceOver's focus, its own words
    /// carry the state and the way back: nothing is announced, and nothing
    /// is asked.
    @Test func aStartWhereTheScreenReaderIsOnLeavesTheNewsToTheDisplayThatTakesTheFocus() async throws {
        let (model, _) = started(voiceOver: true, guestState: reading([talkBack]), interval: .milliseconds(20))
        let said = listen(to: model)
        model.session.keysEdge = .right
        try await settle { model.session.reader.toldOn }
        #expect(model.displayMayTakeFocus)
        // Reads go on every few milliseconds; Settings opens and closes.
        try await Task.sleep(for: .milliseconds(150))
        let reader = model.settingsOpened()
        try await Task.sleep(for: .milliseconds(60))
        model.settingsClosed(reader)
        try await Task.sleep(for: .milliseconds(60))
        #expect(said.lines.isEmpty)
        #expect(model.session.reader.card == nil)
    }

    /// Where something covers the display at that start, VoiceOver is told,
    /// once, at high priority, with the way back.
    @Test func aStartWhereTheScreenReaderIsOnAndSomethingCoversTheDisplayTellsVoiceOverOnceWithTheWayBack() async throws
    {
        let (model, _) = started(voiceOver: true, guestState: reading([talkBack]), interval: .milliseconds(20))
        let said = listen(to: model)
        model.session.keysEdge = .right
        model.alert = AppAlert(title: "Title", message: "Message")
        try await settle { !said.lines.isEmpty }
        // Reads go on every few milliseconds; the cover goes, Settings opens and closes.
        try await Task.sleep(for: .milliseconds(100))
        model.alert = nil
        let reader = model.settingsOpened()
        try await Task.sleep(for: .milliseconds(60))
        model.settingsClosed(reader)
        try await Task.sleep(for: .milliseconds(60))
        #expect(said.lines == [ScreenReaderWords.announcement(on: true, edge: .right)])
        #expect(said.lines.first?.hasSuffix(ScreenReaderWords.wayBack(.right)) == true)
        #expect(said.high == [true])
        #expect(model.session.reader.card == nil)
    }

    /// Turned on in Android's own settings after a start that found it off, it
    /// is told, with nothing over the display too.
    @Test func aScreenReaderTurnedOnInAndroidAfterTheStartIsToldWithTheWayBack() async throws {
        let (model, driver) = started(voiceOver: true, interval: .milliseconds(20))
        let said = listen(to: model)
        model.session.keysEdge = .left
        try await settle { model.session.reader.card == .ask }
        #expect(said.lines.isEmpty)
        driver.screenReaderState = reading([talkBack])
        try await settle { !said.lines.isEmpty }
        try await Task.sleep(for: .milliseconds(100))
        #expect(model.displayMayTakeFocus)
        #expect(said.lines == [ScreenReaderWords.announcement(on: true, edge: .left)])
        #expect(said.high == [true])
    }

    @Test func aStartWhereTheScreenReaderIsOffTellsVoiceOverNothing() async throws {
        let (model, _) = started(voiceOver: true, interval: .milliseconds(20))
        let said = listen(to: model)
        try await settle { model.session.reader.card == .ask }
        try await Task.sleep(for: .milliseconds(100))
        #expect(said.lines.isEmpty)
    }

    @Test func withoutVoiceOverNothingIsSaid() async throws {
        let (model, _) = started(voiceOver: false, guestState: reading([talkBack]))
        let said = listen(to: model)
        _ = await read(model)
        #expect(model.session.reader.isOn)
        #expect(said.lines.isEmpty)
    }

    // MARK: Turning it off is an answer

    @Test func turningItOffInSettingsKeepsTheCardAwayForTheSession() async throws {
        let (model, driver) = started(voiceOver: true, guestState: reading([talkBack]), interval: .milliseconds(20))
        try await settle { model.session.reader.isOn }
        let reader = model.settingsOpened()
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && !model.session.reader.isOn }
        model.settingsClosed(reader)
        try await Task.sleep(for: .milliseconds(150))
        #expect(model.session.reader.card == nil)
        #expect(driver.screenReaderChanges.map(\.on) == [false])
    }

    @Test func turningItOffInAndroidKeepsTheCardAwayForTheSession() async throws {
        let (model, driver) = started(voiceOver: true, guestState: reading([talkBack]), interval: .milliseconds(20))
        try await settle { model.session.reader.isOn }
        driver.screenReaderState = reading([])
        try await settle { model.session.reader.state != nil && !model.session.reader.isOn }
        try await Task.sleep(for: .milliseconds(150))
        #expect(model.session.reader.card == nil)
        // A session that never had it on asks, as before; and so does the next.
        model.powerOff()
        #expect(!model.session.reader.declined)
    }

    // MARK: Another screen reader

    private let menu = "com.example.menu/com.example.menu.Service"
    private let second = "com.example.reader/com.example.reader.SecondService"
    private let vault = "com.example.vault/com.example.vault.Service"

    /// What the guest reports with `services` turned on and bound, with the
    /// request to explore by touch that a screen reader makes (or without it).
    private func guestWith(
        _ services: [String], exploring: Bool = true, installed: String? = nil, booted: Bool = true,
        setupDone: Bool = true
    ) -> ScreenReaderState {
        ScreenReaderState(
            installedService: installed ?? talkBack, enabledServices: services,
            accessibilitySetting: !services.isEmpty, touchExploration: exploring && !services.isEmpty,
            bootCompleted: booted, setupComplete: setupDone)
    }

    /// The next run of a guest that was powered off: the same model starts again.
    private func startAgain(_ model: AppModel) {
        model.refreshPlan()
        model.start(.normal)
        model.finishBoot(model.bootKind(.normal))
    }

    @Test func anotherScreenReaderThatExploresByTouchIsTheScreenReaderOn() async throws {
        let (model, driver) = started(voiceOver: true, guestState: guestWith([other]), interval: .milliseconds(20))
        try await settle { model.session.reader.isOn }
        #expect(model.screenReaderRow == .on)
        // Touches reach it directly, and no card asks about TalkBack.
        #expect(GuestLayer.accessibility(of: model)?.directTouch == true)
        try await Task.sleep(for: .milliseconds(150))
        #expect(model.session.reader.card == nil)
        #expect(driver.screenReaderChanges.isEmpty)
    }

    @Test func aServiceThatDoesNotExploreByTouchIsNoScreenReader() async throws {
        let (model, driver) = started(
            voiceOver: true, guestState: guestWith([menu], exploring: false), interval: .milliseconds(20))
        try await settle { model.session.reader.state != nil }
        #expect(!model.session.reader.isOn)
        #expect(model.screenReaderRow == .off)
        #expect(GuestLayer.accessibility(of: model)?.directTouch == false)
        // The card asks as it does where nothing is on.
        try await settle { model.session.reader.card == .ask }
        #expect(driver.screenReaderChanges.isEmpty)
    }

    @Test func aServiceIsToldByItsWholeComponentNeverByItsClassName() async throws {
        let className = String(talkBack.split(separator: "/")[1])
        let sameClass = "com.example.reader/\(className)"
        let (model, _) = started(guestState: guestWith([sameClass]))
        _ = await read(model)
        // Another package's service with TalkBack's class name is not TalkBack…
        #expect(model.session.reader.state?.talkBackIsOn == false)
        // …and is the other screen reader once it explores by touch.
        #expect(model.session.reader.isOn)
        #expect(model.session.reader.state?.readerInUse(recorded: []) == [sameClass])
    }

    @Test func aServiceBoundBeforeAndroidHasBootedIsNotCounted() async throws {
        let (model, driver) = started(
            voiceOver: true, guestState: guestWith([other], booted: false), interval: .milliseconds(20))
        try await settle { model.session.reader.state != nil }
        #expect(!model.session.reader.isOn)
        #expect(model.screenReaderRow == .checking)
        try await Task.sleep(for: .milliseconds(150))
        #expect(model.session.reader.card == nil)
        driver.screenReaderState = guestWith([other])
        try await settle { model.session.reader.isOn }
        #expect(model.screenReaderRow == .on)
        #expect(model.session.reader.card == nil)
    }

    // MARK: Another screen reader: the switch

    @Test func offTakesOutOnlyTheScreenReaderInUseAndOnPutsItBack() async throws {
        let (model, driver) = started(guestState: guestWith([other]))
        _ = await read(model)
        #expect(model.session.reader.isOn)
        #expect(model.guest?.screenReader.lastReaders == [other])
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(driver.screenReaderChanges == [.init(on: false, service: other)])
        #expect(driver.screenReaderState?.enabledServices == [])
        // The guest remembers which one it was.
        #expect(model.guest?.screenReader.lastReaders == [other])
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .on }
        #expect(driver.screenReaderChanges.last == .init(on: true, service: other))
        #expect(driver.screenReaderState?.enabledServices == [other])
    }

    @Test func offLeavesTheServicesThatAreNotTheScreenReaderOn() async throws {
        // TalkBack is the one in use: its own components go, a service that is
        // not a screen reader stays.
        let (model, driver) = started(guestState: guestWith([talkBack, menu]))
        driver.screenReaderServicesWithoutTouchExploration = [menu]
        _ = await read(model)
        #expect(model.session.reader.isOn)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(driver.screenReaderChanges == [.init(on: false, service: talkBack)])
        #expect(driver.screenReaderState?.enabledServices == [menu])
    }

    @Test func offTakesTheRecordedReaderOutAndLeavesAServiceBesideIt() async throws {
        let (model, driver) = started(guestState: guestWith([menu, other]))
        driver.screenReaderServicesWithoutTouchExploration = [menu]
        model.guest?.screenReader.lastReaders = [other]
        _ = await read(model)
        #expect(model.screenReaderRow == .on)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(driver.screenReaderChanges == [.init(on: false, service: other)])
        #expect(driver.screenReaderState?.enabledServices == [menu])
    }

    @Test func aScreenReaderThatCannotBeToldFromTheOtherServicesIsTurnedOffInAndroid() async throws {
        let (model, driver) = started(guestState: guestWith([menu, other]))
        _ = await read(model)
        #expect(model.session.reader.isOn)
        #expect(model.screenReaderRow == .onInAndroid)
        #expect(model.screenReaderRow.line == ScreenReaderWords.turnOffInAndroid)
        #expect(!model.screenReaderCanChange)
        model.setScreenReader(false)
        try await Task.sleep(for: .milliseconds(50))
        #expect(driver.screenReaderChanges.isEmpty)
    }

    @Test func onTurnsOnTalkBackWhereTheGuestHadNoOtherScreenReader() async throws {
        let (model, driver) = started()
        _ = await read(model)
        #expect(model.guest?.screenReader.lastReaders.isEmpty == true)
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .on }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
        // TalkBack is not recorded: only another screen reader is.
        #expect(model.guest?.screenReader.lastReaders.isEmpty == true)
    }

    // MARK: Another screen reader: what the guest learns

    @Test func aServiceSeenTwiceNotToExploreByTouchIsNoReaderAndTheReaderBesideItIsTold() async throws {
        let (model, driver) = started(guestState: guestWith([menu], exploring: false))
        driver.screenReaderServicesWithoutTouchExploration = [menu]
        _ = await read(model)
        // One reading is not enough: a reader that binds late looks the same.
        #expect(model.screenReaderChoices.notReaders.isEmpty)
        _ = await read(model)
        #expect(model.screenReaderChoices.notReaders == [menu])
        // The reader turned on beside it is told from it: the switch is not dimmed.
        driver.screenReaderState = guestWith([menu, other])
        #expect(await read(model) == .on)
        #expect(model.screenReaderChoices.lastReaders == [other])
        #expect(model.screenReaderCanChange)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(driver.screenReaderChanges == [.init(on: false, service: other)])
        #expect(driver.screenReaderState?.enabledServices == [menu])
    }

    @Test func aReaderIsToldFromAServiceSeenBeforeAfterTalkBackIsTurnedOffInAndroid() async throws {
        let (model, driver) = started(guestState: guestWith([menu], exploring: false))
        _ = await read(model)
        _ = await read(model)
        model.guest?.screenReader.lastReaders = [vault]
        // TalkBack in use beside only the service known to be no reader: the
        // other reader is forgotten, so that On gives TalkBack.
        driver.screenReaderState = guestWith([talkBack, menu])
        #expect(await read(model) == .on)
        #expect(model.screenReaderChoices.lastReaders.isEmpty)
        // Beside another service it is not alone: nothing is recorded, and the
        // switch is not dimmed while TalkBack is on.
        driver.screenReaderState = guestWith([talkBack, menu, other])
        #expect(await read(model) == .on)
        #expect(model.screenReaderChoices.lastReaders.isEmpty)
        // TalkBack turned off in Android: the one that is left is the reader.
        driver.screenReaderState = guestWith([menu, other])
        #expect(await read(model) == .on)
        #expect(model.screenReaderChoices.lastReaders == [other])
    }

    @Test func aServiceThatCouldBeTheReaderAndIsNotKnownToBeNoneKeepsTheSwitchDimmed() async throws {
        // Two packages first seen together with the request to explore on.
        let (model, driver) = started(guestState: guestWith([menu, other]))
        #expect(await read(model) == .onInAndroid)
        #expect(model.screenReaderChoices.lastReaders.isEmpty && model.screenReaderChoices.notReaders.isEmpty)
        // Seen twice without it, the menu is known, and the reader is not in doubt.
        driver.screenReaderState = guestWith([menu], exploring: false)
        _ = await read(model)
        _ = await read(model)
        driver.screenReaderState = guestWith([menu, other])
        #expect(await read(model) == .on)
    }

    @Test func theServicesOfOneReaderAreRecordedAndTurnedOffAndOnTogether() async throws {
        let (model, driver) = started(guestState: guestWith([other, second]))
        #expect(await read(model) == .on)
        #expect(model.screenReaderChoices.lastReaders == [other, second])
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(driver.screenReaderChanges == [.init(on: false, services: [other, second])])
        #expect(driver.screenReaderState?.enabledServices == [])
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .on }
        #expect(driver.screenReaderChanges.last == .init(on: true, services: [other, second]))
        #expect(driver.screenReaderState?.enabledServices == [other, second])
    }

    @Test func aReaderLastUsedIsReplacedByAnotherAndForgottenWhereTalkBackIsUsedAlone() async throws {
        let (model, driver) = started(guestState: guestWith([other]))
        _ = await read(model)
        #expect(model.screenReaderChoices.lastReaders == [other])
        // Another reader seen alone replaces it.
        driver.screenReaderState = guestWith([vault])
        _ = await read(model)
        #expect(model.screenReaderChoices.lastReaders == [vault])
        // TalkBack seen alone ends it: the switch then gives TalkBack.
        driver.screenReaderState = guestWith([talkBack])
        _ = await read(model)
        #expect(model.screenReaderChoices.lastReaders.isEmpty)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .on }
        #expect(driver.screenReaderChanges.last == .init(on: true, service: talkBack))
        #expect(driver.screenReaderState?.enabledServices == [talkBack])
    }

    @Test func offTakesOutTalkBackAndTheReaderBesideItInTwoChangesAndSaysSoOnce() async throws {
        let (model, driver) = started(guestState: guestWith([talkBack, other]))
        let said = listen(to: model)
        #expect(await read(model) == .on)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(driver.screenReaderChanges == [.init(on: false, service: talkBack), .init(on: false, service: other)])
        #expect(driver.screenReaderState?.enabledServices == [])
        // No failure is said: the switch ended off, as it was asked to.
        #expect(said.lines == [ScreenReaderWords.announcement(on: false, edge: model.session.keysEdge)])
    }

    @Test func offWithTheRecordedReaderBesideTalkBackIsOneChange() async throws {
        let (model, driver) = started(guestState: guestWith([talkBack, other]))
        model.guest?.screenReader.lastReaders = [other]
        #expect(await read(model) == .on)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(driver.screenReaderChanges == [.init(on: false, service: other)])
        #expect(driver.screenReaderState?.enabledServices == [])
    }

    @Test func offWithTalkBackBesideAServiceThatStillReadsAsExploringIsReadAgainAndTakesNothingElseOut() async throws {
        // Android's report of the change is read before the service that lost
        // TalkBack's company stops asking to explore by touch: one reading is no
        // reason to record it as the reader or to turn it off.
        let (model, driver) = started(guestState: guestWith([talkBack, vault]))
        let said = listen(to: model)
        driver.screenReaderServicesWithoutTouchExploration = [vault]
        driver.screenReaderReportLagsTouchExploration = true
        #expect(await read(model) == .on)
        let reads = driver.screenReaderReads
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(driver.screenReaderChanges == [.init(on: false, service: talkBack)])
        #expect(driver.screenReaderReads == reads + 1)
        #expect(driver.screenReaderState?.enabledServices == [vault])
        #expect(model.screenReaderChoices == ScreenReaderChoices())
        #expect(said.lines == [ScreenReaderWords.announcement(on: false, edge: model.session.keysEdge)])
    }

    @Test func offTakesOutAReaderNotOnRecordThatTheSecondReadingConfirmsAndRecordsNothing() async throws {
        let (model, driver) = started(guestState: guestWith([talkBack, other]))
        driver.screenReaderReportLagsTouchExploration = true
        #expect(await read(model) == .on)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(driver.screenReaderChanges == [.init(on: false, service: talkBack), .init(on: false, service: other)])
        #expect(driver.screenReaderState?.enabledServices == [])
        #expect(model.screenReaderChoices == ScreenReaderChoices())
    }

    @Test func anOffWhoseSecondChangeFailsLeavesTheReaderOnSaysSoAndTriesAgain() async throws {
        let (model, driver) = started(guestState: guestWith([talkBack, other]))
        let said = listen(to: model)
        driver.screenReaderChangeThrowsAt = 2
        #expect(await read(model) == .on)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.session.reader.failure != nil }
        // TalkBack is out and the reader is not: the switch shows what is on,
        // with the failure and Try Again, and VoiceOver hears the reason.
        let reason = AdbFailure(.io(EIO), activity: .screenReader).localizedDescription
        #expect(said.lines == [ScreenReaderWords.changeFailure(turningOn: false, reason: reason)])
        try await settle { model.session.reader.isOn }
        #expect(driver.screenReaderState?.enabledServices == [other])
        #expect(model.session.reader.failure == .init(turningOn: false, reason: reason))
        #expect(model.screenReaderRow == .failed(turningOn: false, reason: reason))
        // Try Again takes the reader out, and nothing else changes.
        driver.screenReaderChangeThrowsAt = nil
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        #expect(
            driver.screenReaderChanges == [
                .init(on: false, service: talkBack), .init(on: false, service: other), .init(on: false, service: other),
            ])
        #expect(driver.screenReaderState?.enabledServices == [])
        #expect(model.session.reader.failure == nil)
    }

    @Test func aScreenReaderInUseIsOnWhereTheImageHasNoTalkBack() async throws {
        let guestState = ScreenReaderState(
            installedService: nil, enabledServices: [other], accessibilitySetting: true, touchExploration: true)
        let (model, driver) = started(voiceOver: true, guestState: guestState, interval: .milliseconds(20))
        try await settle { model.session.reader.isOn }
        // It is on before the image is said to have none: no card, a switch
        // that shows on and turns it off.
        #expect(model.screenReaderRow == .on)
        #expect(model.screenReaderCanChange)
        let reader = model.session.reader
        #expect(ScreenReaderWords.displayValue(reader) == String(localized: "Android\u{2019}s screen reader on"))
        #expect(
            ScreenReaderWords.displayHint(reader, edge: .right, offersAction: false)?
                .hasPrefix(ScreenReaderWords.displayHintDirect) == true)
        try await Task.sleep(for: .milliseconds(150))
        #expect(model.session.reader.card == nil)
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && !model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: false, service: other)])
        #expect(driver.screenReaderState?.enabledServices == [])
    }

    // MARK: Another screen reader: a recorded one that is gone or does not bind

    @Test func aRecordedReaderWhosePackageIsGoneIsReplacedByTalkBackWithNoFailure() async throws {
        let (model, driver) = started()
        let said = listen(to: model)
        driver.screenReaderUninstalled = ["com.example.reader"]
        model.guest?.screenReader.lastReaders = [other]
        _ = await read(model)
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .on }
        // The refused change wrote nothing; the switch then turned on TalkBack
        // and the record is gone.
        #expect(driver.screenReaderChanges == [.init(on: true, service: other), .init(on: true, service: talkBack)])
        #expect(driver.screenReaderState?.enabledServices == [talkBack])
        #expect(model.screenReaderChoices.lastReaders.isEmpty)
        #expect(said.lines == [ScreenReaderWords.announcement(on: true, edge: model.session.keysEdge)])
    }

    @Test func aRecordedReaderThatDoesNotBindShowsOffAndKeepsItsRecord() async throws {
        let (model, driver) = started()
        driver.screenReaderServicesWithoutTouchExploration = [other]
        model.guest?.screenReader.lastReaders = [other]
        _ = await read(model)
        model.setScreenReader(true)
        try await settle {
            if case .failed(true, _) = model.screenReaderRow { return true }
            return false
        }
        #expect(!model.session.reader.isOn)
        // A miss may be a reader that binds late: its package is there, so the
        // record stays.
        #expect(model.screenReaderChoices.lastReaders == [other])
        #expect(model.session.reader.recordedMissed)
        #expect(driver.screenReaderChanges == [.init(on: true, service: other)])
    }

    @Test func afterOneMissOfTheRecordedReaderTheNextTurnOnIsTalkBackAndTheRecordStays() async throws {
        let (model, driver) = started()
        driver.screenReaderServicesWithoutTouchExploration = [other]
        model.guest?.screenReader.lastReaders = [other]
        _ = await read(model)
        model.setScreenReader(true)
        try await settle {
            if case .failed(true, _) = model.screenReaderRow { return true }
            return false
        }
        // Try Again, or the switch: TalkBack, which the record does not stop.
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: true, service: other), .init(on: true, service: talkBack)])
        #expect(model.session.reader.state?.talkBackIsOn == true)
        #expect(model.screenReaderChoices.lastReaders == [other])
        // TalkBack in use alone does not end the record while the miss stands,
        // even where Android dropped the reader from its list.
        driver.screenReaderState = guestWith([talkBack])
        _ = await read(model)
        #expect(model.screenReaderChoices.lastReaders == [other])
        #expect(model.session.reader.recordedMissed)
        // The reader, seen in use by itself, is as it was: the miss is over and
        // the next turn-on starts it.
        driver.screenReaderServicesWithoutTouchExploration = []
        driver.screenReaderState = guestWith([other])
        _ = await read(model)
        #expect(!model.session.reader.recordedMissed)
        #expect(model.screenReaderChoices.lastReaders == [other])
        model.setScreenReader(false)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .off }
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.isOn }
        #expect(
            driver.screenReaderChanges.suffix(2) == [.init(on: false, service: other), .init(on: true, service: other)])
    }

    /// Turns the reader on record on from the switch, which does not start.
    private func missed(voiceOver: Bool = false) async throws -> (AppModel, StubDriver, Said) {
        let (model, driver) = started(voiceOver: voiceOver)
        let said = listen(to: model)
        driver.screenReaderServicesWithoutTouchExploration = [other]
        model.guest?.screenReader.lastReaders = [other]
        _ = await read(model)
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.failure != nil }
        return (model, driver, said)
    }

    @Test func aRecordedReaderThatDoesNotStartSaysSoAndThatTryAgainTurnsOnTalkBack() async throws {
        let (model, driver, said) = try await missed()
        #expect(model.screenReaderRow == .failed(turningOn: true, reason: ScreenReaderWords.didntStart))
        #expect(model.screenReaderRow.line == ScreenReaderWords.didntChange(turningOn: true))
        #expect(model.screenReaderRow.offersTryAgain)
        #expect(said.lines == [ScreenReaderWords.changeFailure(turningOn: true, reason: ScreenReaderWords.didntStart)])
        // What the words promise, which Try Again does.
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: true, service: other), .init(on: true, service: talkBack)])
        #expect(model.session.reader.state?.talkBackIsOn == true)
    }

    /// A reader that crashes as it starts may leave Android's list naming it
    /// with accessibility off.
    @Test func aRecordedReaderThatLeavesAccessibilityOffDidNotStart() async throws {
        let (model, driver) = started()
        model.guest?.screenReader.lastReaders = [other]
        _ = await read(model)
        driver.screenReaderChangeReport = ScreenReaderState(
            installedService: talkBack, enabledServices: [other], accessibilitySetting: false)
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.failure != nil }
        #expect(model.screenReaderRow == .failed(turningOn: true, reason: ScreenReaderWords.didntStart))
    }

    /// Failures that are not the reader's, or where Try Again could not turn on
    /// TalkBack.
    enum OtherFailure: CaseIterable, Sendable {
        /// Android is still booting: it is the virtual machine that is not ready.
        case booting
        /// The system has no TalkBack to turn on in the reader's place.
        case noTalkBack
        /// TalkBack, turned on after the reader did not start, did not turn on.
        case talkBackAfterTheMiss
        /// TalkBack, turned on in place of a reader that is gone, did not turn
        /// on.
        case talkBackForAGoneReader
    }

    @Test(arguments: OtherFailure.allCases)
    func aFailureThatIsNotTheReadersKeepsItsWords(_ failure: OtherFailure) async throws {
        let (model, driver) = started()
        driver.screenReaderServicesWithoutTouchExploration = [other]
        model.guest?.screenReader.lastReaders = [other]
        _ = await read(model)
        if failure == .talkBackAfterTheMiss {
            model.setScreenReader(true)
            try await settle { model.session.reader.changing == nil && model.session.reader.failure != nil }
        }
        if failure == .talkBackForAGoneReader { driver.screenReaderUninstalled = ["com.example.reader"] }
        driver.screenReaderChangeReport =
            switch failure {
            case .booting: guestWith([other], exploring: false, booted: false)
            case .noTalkBack:
                ScreenReaderState(installedService: nil, enabledServices: [other], accessibilitySetting: true)
            case .talkBackAfterTheMiss, .talkBackForAGoneReader: guestWith([])
            }
        let said = listen(to: model)
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.failure != nil }
        #expect(model.screenReaderRow == .failed(turningOn: true, reason: ScreenReaderWords.notReady))
        #expect(said.lines == [ScreenReaderWords.changeFailure(turningOn: true, reason: ScreenReaderWords.notReady)])
    }

    /// Settings draws the reason under the switch, where VoiceOver reads it. SwiftUI publishes the elements
    /// only while the Simulator's `ApplicationAccessibilityEnabled` preference is on, and the test says so
    /// where it finds none.
    @Test func settingsShowsThatTheReaderDidNotStartUnderTheSwitch() async throws {
        let (model, _, _) = try await missed()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let container = UIViewController()
        lease.window.rootViewController = container
        let settings = UIHostingController(rootView: SessionSettingsSheet(large: true).environment(model))
        container.addChild(settings)
        settings.view.frame = CGRect(x: 0, y: 0, width: 390, height: 2600)
        container.view.addSubview(settings.view)
        settings.didMove(toParent: container)
        defer {
            settings.willMove(toParent: nil)
            settings.view.removeFromSuperview()
            settings.removeFromParent()
        }
        var labels: [String] = []
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline, !labels.contains(where: { $0.contains(ScreenReaderWords.didntStart) }) {
            try await Task.sleep(for: .milliseconds(250))
            settings.view.setNeedsLayout()
            settings.view.layoutIfNeeded()
            labels = SideKeysTouchTests.elements(in: settings.view).map(\.label)
        }
        try #require(
            !labels.isEmpty, "Settings published no accessibility elements: is ApplicationAccessibilityEnabled set?")
        #expect(labels.contains { $0.contains(ScreenReaderWords.didntStart) }, "\(labels)")
        #expect(!labels.contains { $0.contains(ScreenReaderWords.notReady) }, "\(labels)")
        #expect(labels.contains(ScreenReaderWords.tryAgain), "\(labels)")
    }

    @Test func aMissOfTheRecordedReaderIsOverWithTheRunAndTheNextRunAsksItFirst() async throws {
        let (model, driver) = started()
        driver.screenReaderServicesWithoutTouchExploration = [other]
        model.guest?.screenReader.lastReaders = [other]
        _ = await read(model)
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.recordedMissed }
        #expect(model.screenReaderChoices.lastReaders == [other])
        // The next run is a session of its own, and the reader may bind there.
        model.powerOff()
        driver.screenReaderServicesWithoutTouchExploration = []
        driver.screenReaderState = guestWith([])
        startAgain(model)
        #expect(!model.session.reader.recordedMissed)
        #expect(await read(model) == .off)
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.session.reader.isOn }
        #expect(driver.screenReaderChanges.map(\.services) == [[other], [other]])
    }

    // MARK: The card offers the reader the guest last used

    @Test func theCardOffersTheReaderTheGuestLastUsedAndTurnOnStartsIt() async throws {
        let (model, driver) = started(voiceOver: true)
        model.guest?.screenReader.lastReaders = [other]
        try await settle { model.session.reader.card == .ask }
        #expect(model.screenReaderCardTitle == ScreenReaderWords.askTitle(offeringOwnReader: true))
        #expect(model.screenReaderCardTitle != ScreenReaderWords.askTitle(offeringOwnReader: false))
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: true, service: other)])
        #expect(model.session.reader.card == nil)
        #expect(model.screenReaderChoices.lastReaders == [other])
    }

    @Test func theCardAsksAboutTalkBackWhereTheGuestHasNoReaderOnRecord() async throws {
        let (model, driver) = started(voiceOver: true)
        try await settle { model.session.reader.card == .ask }
        #expect(model.screenReaderCardTitle == ScreenReaderWords.askTitle(offeringOwnReader: false))
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: true, service: talkBack)])
    }

    @Test func aRecordedReaderThatIsGoneMakesTheCardAskAboutTalkBackInstead() async throws {
        let (model, driver) = started(voiceOver: true)
        let said = listen(to: model)
        driver.screenReaderUninstalled = ["com.example.reader"]
        model.guest?.screenReader.lastReaders = [other]
        try await settle { model.session.reader.card == .ask }
        model.turnOnScreenReaderFromCard()
        try await settle { model.screenReaderChoices.lastReaders.isEmpty && model.session.reader.changing == nil }
        // Nothing was turned on and no failure is shown or said: the card goes
        // on, asking about TalkBack, and says so.
        #expect(driver.screenReaderChanges == [.init(on: true, service: other)])
        #expect(model.session.reader.card == .ask)
        #expect(model.session.reader.cardFailure == nil)
        #expect(!model.session.reader.isOn)
        #expect(model.screenReaderCardTitle == ScreenReaderWords.askTitle(offeringOwnReader: false))
        #expect(said.lines.dropFirst() == [ScreenReaderWords.askTitle(offeringOwnReader: false)])
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: true, service: other), .init(on: true, service: talkBack)])
        #expect(model.session.reader.card == nil)
    }

    @Test func afterAMissTheCardAsksAboutTalkBackAndItsTurnOnStartsIt() async throws {
        let (model, driver) = started(voiceOver: true)
        let said = listen(to: model)
        driver.screenReaderServicesWithoutTouchExploration = [other]
        model.guest?.screenReader.lastReaders = [other]
        try await settle { model.session.reader.card == .ask }
        #expect(model.screenReaderCardTitle == ScreenReaderWords.askTitle(offeringOwnReader: true))
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.changing == nil && model.session.reader.failure != nil }
        // The reader did not bind: the card stays with what went wrong, and asks
        // about what its Turn On will start now.
        #expect(model.session.reader.card == .ask)
        #expect(!model.session.reader.isOn)
        #expect(model.screenReaderChoices.lastReaders == [other])
        #expect(model.screenReaderCardTitle == ScreenReaderWords.askTitle(offeringOwnReader: false))
        #expect(model.session.reader.cardFailure == ScreenReaderWords.didntStart)
        #expect(
            said.lines.dropFirst() == [
                ScreenReaderWords.changeFailure(turningOn: true, reason: ScreenReaderWords.didntStart)
            ])
        model.turnOnScreenReaderFromCard()
        try await settle { model.session.reader.isOn }
        #expect(driver.screenReaderChanges == [.init(on: true, service: other), .init(on: true, service: talkBack)])
        #expect(model.session.reader.card == nil)
        #expect(model.screenReaderChoices.lastReaders == [other])
    }

    @Test func escapeOnTheCardAnswersAsNotNowOnTheQuestionAndAsOKOnTheNotice() async throws {
        let (model, driver) = started(voiceOver: true)
        try await settle { model.session.reader.card == .ask }
        model.escapeScreenReaderCard()
        #expect(model.session.reader.card == nil)
        #expect(model.session.reader.declined)
        #expect(model.screenReaderChoices.cardDeclined == false)
        #expect(driver.screenReaderChanges.isEmpty)
        model.powerOff()
        driver.screenReaderState = ScreenReaderState(installedService: nil, enabledServices: [])
        startAgain(model)
        try await settle { model.session.reader.card == .unavailable }
        model.escapeScreenReaderCard()
        #expect(model.session.reader.card == nil)
        #expect(driver.screenReaderChanges.isEmpty)
        // With no card it does nothing.
        model.escapeScreenReaderCard()
        #expect(model.session.reader.card == nil)
    }
    @Test func theScreenReaderLastUsedIsRememberedAcrossPowerOffAndANewStart() async throws {
        let (model, driver) = started(guestState: guestWith([other]))
        _ = await read(model)
        model.powerOff()
        // The next run starts with Android's own settings: the list is empty.
        driver.screenReaderState = guestWith([])
        startAgain(model)
        #expect(await read(model) == .off)
        model.setScreenReader(true)
        try await settle { model.session.reader.changing == nil && model.screenReaderRow == .on }
        #expect(driver.screenReaderChanges == [.init(on: true, service: other)])
    }

    // MARK: Don't Ask Again

    @Test func dontAskAgainKeepsTheCardAwayInThisGuestAcrossPowerOffAndANewStart() async throws {
        let (model, driver) = started(voiceOver: true, interval: .milliseconds(20))
        try await settle { model.session.reader.card == .ask }
        model.declineScreenReaderCard(forGood: true)
        #expect(model.session.reader.card == nil)
        #expect(model.guest?.screenReader.cardDeclined == true)
        model.powerOff()
        // The run's own answer is gone with the run; the guest's stays.
        #expect(!model.session.reader.declined)
        driver.screenReaderState = guestWith([])
        startAgain(model)
        let reads = driver.screenReaderReads
        try await settle { driver.screenReaderReads > reads + 2 }
        try await Task.sleep(for: .milliseconds(100))
        #expect(model.session.reader.card == nil)
        #expect(driver.screenReaderChanges.isEmpty)
    }

    @Test func dontAskAgainSurvivesTheAppBeingLaunchedAgain() async throws {
        let (model, _) = started(voiceOver: true, interval: .milliseconds(20))
        try await settle { model.session.reader.card == .ask }
        model.declineScreenReaderCard(forGood: true)
        let saved = try JSONEncoder().encode(model.guest)
        let (relaunched, driver) = started(
            voiceOver: true, interval: .milliseconds(20), guest: try JSONDecoder().decode(Guest.self, from: saved))
        let reads = driver.screenReaderReads
        try await settle { driver.screenReaderReads > reads + 2 }
        try await Task.sleep(for: .milliseconds(100))
        #expect(relaunched.session.reader.card == nil)
    }

    @Test func notNowIsNotRememberedByTheGuest() async throws {
        let (model, _) = started(voiceOver: true, interval: .milliseconds(20))
        try await settle { model.session.reader.card == .ask }
        model.declineScreenReaderCard()
        #expect(model.guest?.screenReader.cardDeclined == false)
        model.powerOff()
        startAgain(model)
        try await settle { model.session.reader.card == .ask }
    }

    // MARK: The Power menu without a screen reader

    @Test func thePowerMenuActionAsksAgainAfterDontAskAgain() async throws {
        let (model, driver) = started(voiceOver: true, interval: .milliseconds(20))
        try await settle { model.session.reader.card == .ask }
        model.declineScreenReaderCard(forGood: true)
        #expect(model.offerScreenReaderForPowerMenu())
        #expect(model.session.reader.card == .ask)
        // The answer given stands: no card comes by itself, after this one is put away either.
        model.declineScreenReaderCard()
        let reads = driver.screenReaderReads
        try await settle { driver.screenReaderReads > reads + 2 }
        #expect(model.session.reader.card == nil)
        #expect(model.guest?.screenReader.cardDeclined == true)
    }

    @Test func thePowerMenuActionSaysThatTheReaderIsTurningOn() async throws {
        let (model, _) = started(voiceOver: true, interval: .seconds(3))
        try await settle { model.session.reader.card == .ask }
        model.declineScreenReaderCard()
        let said = listen(to: model)
        #expect(model.session.reader.beginChange(turningOn: true))
        #expect(model.offerScreenReaderForPowerMenu())
        #expect(model.session.reader.card == nil)
        #expect(said.lines == [ScreenReaderWords.turningOn])
    }

    // MARK: While Android's setup wizard runs

    @Test func theSetupWizardsHintSaysAndroidNeedsItsScreenReader() async throws {
        let (model, driver) = started(voiceOver: true, guestState: guestWith([], setupDone: false))
        model.followVoiceOver()
        _ = await read(model)
        #expect(GuestLayer.accessibility(of: model)?.hint == ScreenReaderWords.displayHintSetup)
        // The wizard has ended: the hint is the ordinary one.
        driver.screenReaderState = guestWith([])
        _ = await read(model)
        #expect(GuestLayer.accessibility(of: model)?.hint == ScreenReaderWords.displayHintOff)
        // A screen reader on, the wizard's or the person's own: touches go through.
        for services in [[talkBack], [other]] {
            driver.screenReaderState = guestWith(services, setupDone: false)
            _ = await read(model)
            #expect(GuestLayer.accessibility(of: model)?.hint?.hasPrefix(ScreenReaderWords.displayHintDirect) == true)
        }
    }

    @Test func theSetupHintWaitsForAndroidToHaveBooted() async throws {
        let (model, _) = started(voiceOver: true, guestState: guestWith([], booted: false, setupDone: false))
        model.followVoiceOver()
        _ = await read(model)
        #expect(model.screenReaderAction == nil)
        #expect(GuestLayer.accessibility(of: model)?.actionName == nil)
        #expect(GuestLayer.accessibility(of: model)?.hint == nil)
    }

    // MARK: VoiceOver's action on Android's screen and on the Settings key

    @Test func voiceOversActionTurnsTheReaderOnAndThenOffSayingSo() async throws {
        let (model, _) = started(voiceOver: true, guestState: guestWith([]))
        model.followVoiceOver()
        _ = await read(model)
        let on = try #require(model.screenReaderAction)
        #expect(on.turningOn)
        #expect(on.name == ScreenReaderWords.actionName(turningOn: true))
        #expect(GuestLayer.accessibility(of: model)?.actionName == on.name)
        let said = listen(to: model)
        model.switchScreenReaderFromAction(on.turningOn)
        // None while the change runs.
        #expect(model.screenReaderAction == nil)
        try await settle { model.session.reader.changing == nil }
        #expect(model.session.reader.isOn)
        #expect(
            said.lines == [
                ScreenReaderWords.turningOn, ScreenReaderWords.announcement(on: true, edge: model.session.keysEdge),
            ])
        // On, the display takes touches directly and has no action; the Settings key's turns the
        // screen reader off.
        #expect(GuestLayer.accessibility(of: model)?.actionName == nil)
        let off = try #require(model.screenReaderAction)
        #expect(!off.turningOn)
        #expect(off.name == ScreenReaderWords.actionName(turningOn: false))
        said.lines = []
        model.switchScreenReaderFromAction(off.turningOn)
        try await settle { said.lines.count == 2 }
        #expect(!model.session.reader.isOn)
        #expect(
            said.lines == [
                ScreenReaderWords.turningOff, ScreenReaderWords.announcement(on: false, edge: model.session.keysEdge),
            ])
    }

    @Test func thereIsNoActionWithoutVoiceOverOrWithoutAScreenReaderInTheImage() async throws {
        for (voiceOver, state) in [
            (false, guestWith([])), (true, ScreenReaderState(installedService: nil, enabledServices: [])),
        ] {
            let (model, _) = started(voiceOver: voiceOver, guestState: state)
            model.followVoiceOver()
            _ = await read(model)
            #expect(model.screenReaderAction == nil, "VoiceOver \(voiceOver)")
            #expect(GuestLayer.accessibility(of: model)?.actionName == nil, "VoiceOver \(voiceOver)")
            #expect(GuestLayer.accessibility(of: model)?.hint == nil, "VoiceOver \(voiceOver)")
        }
    }

    /// The action on Android's screen itself, as the session hosts it.
    @Test func theActionOnAndroidsScreenTurnsTheReaderOn() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _) = started(voiceOver: true, guestState: guestWith([]))
        model.followVoiceOver()
        _ = await read(model)
        let controller = ScreenTree.host(GuestLayer(), model: model, in: lease)
        func display(in view: UIView) -> GuestMetalView? {
            view as? GuestMetalView ?? view.subviews.lazy.compactMap { display(in: $0) }.first
        }
        let found = await ScreenTree.eventually { () -> UIAccessibilityCustomAction? in
            let element = display(in: controller.view)?.accessibilityElements?.first as? NSObject
            return element?.accessibilityCustomActions?.first
        }
        let action = try #require(found, "Android\u{2019}s screen has no action")
        #expect(action.name == ScreenReaderWords.actionName(turningOn: true))
        #expect(action.actionHandler?(action) == true)
        #expect(model.session.reader.changing == true)
        try await settle { model.session.reader.changing == nil }
        #expect(model.session.reader.isOn)
    }

    @Test func aGuestThatIsNotRunningHasNoSwitchToTurn() async throws {
        let (model, _) = started()
        _ = await read(model)
        #expect(model.screenReaderCanChange)
        model.powerOff()
        #expect(!model.offersScreenReader)
        #expect(!model.screenReaderCanChange)
    }

    // MARK: The words

    @Test func theDisplaySaysWhatItHasAndOffersNoHintWhereThereIsNoScreenReader() async throws {
        let (model, driver) = started(voiceOver: true)
        model.followVoiceOver()
        let reader = model.session.reader
        #expect(
            ScreenReaderWords.displayValue(reader)
                == String(localized: "Checking Android\u{2019}s screen reader\u{2026}"))
        #expect(GuestLayer.accessibility(of: model)?.hint == nil)
        _ = await read(model)
        #expect(GuestLayer.accessibility(of: model)?.hint == ScreenReaderWords.displayHintOff)
        driver.screenReaderState = ScreenReaderState(installedService: nil, enabledServices: [])
        _ = await read(model)
        #expect(GuestLayer.accessibility(of: model)?.hint == nil)
        #expect(
            ScreenReaderWords.displayValue(reader)
                == String(localized: "No screen reader for Android in this system image"))
    }

    @Test func theWordsKeepTalkBackToTheTitle() {
        let edges: [KeysEdge?] = [.right, .left, nil]
        let explanations =
            edges.flatMap { edge in
                [
                    ScreenReaderWords.wayBack(edge),
                    ScreenReaderWords.announcement(on: true, edge: edge),
                    ScreenReaderWords.announcement(on: false, edge: edge),
                ]
            } + [
                ScreenReaderWords.footer, ScreenReaderWords.cantRead, ScreenReaderWords.canRead,
                ScreenReaderWords.noReader, ScreenReaderWords.displayHintDirect, ScreenReaderWords.displayHintOff,
                ScreenReaderWords.displayHintSetup, ScreenReaderWords.turnOffInAndroid,
                ScreenReaderWords.actionName(turningOn: true), ScreenReaderWords.actionName(turningOn: false),
                ScreenReaderWords.changeFailure(turningOn: true, reason: ""), ScreenReaderWords.notReady,
            ]
        for text in explanations {
            #expect(!text.contains("TalkBack"), "\(text)")
            #expect(!text.localizedCaseInsensitiveContains("guest"), "\(text)")
        }
        #expect(ScreenReaderWords.title == "Screen reader")
        #expect(ScreenReaderWords.askTitle(offeringOwnReader: false).contains("TalkBack"))
        #expect(!ScreenReaderWords.askTitle(offeringOwnReader: true).contains("TalkBack"))
    }
}
