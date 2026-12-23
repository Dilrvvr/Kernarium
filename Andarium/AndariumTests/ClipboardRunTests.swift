// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
import UIKit
@testable import Andarium

/// What the real runtime does with the clipboard bridge over a run: it makes the bridge for a run of a release that
/// offers the clipboard, whatever the switch says, takes Android's copies only where the switch or the version says so,
/// gives the session its Paste offer (the keyboard's keys are not in front of the bridge), starts the
/// guest's session at the start and at each restart, connects once Android has booted, follows the application's
/// edges, and takes everything away when the run ends. The guest the run starts is a stand-in that returns when the test lets it.
@MainActor
@Suite(.serialized)
final class ClipboardRunTests {
    // The model of a test adopts the process's App Intent hub, which the suites of Add to Home Screen replace: these
    // take turns with them (`AndroidAppsHubLock`).
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    private nonisolated final class Run: @unchecked Sendable {
        private let lock = NSLock()
        private var began = false
        private let gate = DispatchSemaphore(value: 0)
        func body() -> Int32 {
            lock.withLock { began = true }
            gate.wait()
            return 0
        }
        var hasBegun: Bool { lock.withLock { began } }
        func end() { gate.signal() }
    }

    private struct Rig {
        let model: AppModel
        let runtime: LiveRuntime
        let directory: URL
        let sync: SyncRig
    }

    /// A model on a real runtime whose guest has the switch `stored`, in a release that offers the clipboard if
    /// `offered`, in a version that offers automatic sync if `syncOffered`. The sync of a run that has one is the
    /// rig's: a fake pasteboard and connection on a virtual clock.
    private func rig(
        stored: Bool = true, offered: Bool = true, syncOffered: Bool = true, withoutSync: Bool = false
    ) throws -> Rig {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: systemDirectory)
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 41_000_000_000)
        var guest = Guest.fresh(on: host)
        guest.clipboard = stored
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(version: "17", release: "r33", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        model.clipboardOffered = offered
        model.clipboardSyncOffered = syncOffered
        model.clipboardCopiesWithoutSync = withoutSync
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")))
        runtime.clipboardOffered = offered
        model.driver = runtime
        model.snapshotDriver = runtime
        runtime.prepareFilesOverride = { _ in }
        let sync = SyncRig()
        runtime.makeClipboard = { sync.adopt(receivesAndroidCopies: $0, automatic: $1, forward: $2) }
        return Rig(model: model, runtime: runtime, directory: directory, sync: sync)
    }

    private func layOut(_ runtime: LiveRuntime) {
        let view = GuestMetalView(frame: .zero, device: nil)
        runtime.viewDidLayout(view, GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
    }

    private func until(_ seconds: Double = 30, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while !condition(), ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(5)) }
        return condition()
    }

    private func begin(_ rig: Rig, _ run: Run, mode: StartMode = .normal) async throws {
        rig.runtime.guestRunOverride = { run.body() }
        rig.model.start(mode)
        layOut(rig.runtime)
        try #require(await until { run.hasBegun }, "the run never began")
    }

    private func finish(_ rig: Rig, _ run: Run) async {
        run.end()
        _ = await until { rig.model.phase == .home || rig.model.phase == .failed }
        try? FileManager.default.removeItem(at: rig.directory)
    }

    private func completeBoot(_ rig: Rig) {
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
    }

    // MARK: The capability

    @Test func aRunWithTheCapabilityHasABridgeAndAPasteControlAndNoGateInFrontOfTheKeys() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        let sync = try #require(rig.runtime.clipboard)
        #expect(sync === rig.sync.sync)
        #expect(rig.runtime.keyboardMouse.input.gate == nil, "Command-V is not claimed")
        #expect(rig.model.clipboardPaste === sync)
        await finish(rig, run)
        #expect(rig.runtime.clipboard == nil)
        #expect(rig.runtime.keyboardMouse.input.gate == nil)
        #expect(rig.model.clipboardPaste == nil)
        #expect(rig.sync.link.closes >= 1, "the connection ended with the run")
    }

    /// Android's copy, then the device's: what each side got. The card and the tap are the same whatever the switch
    /// says; only Android's copy depends on it.
    private func exchange(_ rig: Rig) async throws {
        completeBoot(rig)
        NotificationCenter.default.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        rig.sync.sync.gateResponderChanged(true)
        rig.sync.connect()
        rig.sync.guest.copy("from android")
        rig.sync.pump()
        rig.sync.wait(600)
    }

    private func sendFromTheDevice(_ rig: Rig, automatic: Bool = false) throws {
        rig.sync.pasteboard.copyOnDevice("from the device")
        rig.sync.sync.checkOffer()
        if automatic {
            #expect(rig.model.clipboardOffer == nil, "the copy goes by itself: no card")
            #expect(rig.sync.reads.count == 1)
            rig.sync.reads.finish()
        } else {
            #expect(rig.model.clipboardOffer != nil, "the card is offered for the copy made on the device")
            let paste = try #require(rig.model.clipboardPaste)
            let tap = try #require(paste.pasteControlActivated())
            paste.pasteControlLoaded(tapNo: tap, body: ClipboardFrame.Body(plain: "from the device"))
        }
        rig.sync.pump()
        #expect(rig.sync.guest.appliedSets == [ClipboardFrame.Body(plain: "from the device")])
        #expect(
            rig.sync.pasteboard.contentReads == (automatic ? 1 : 0),
            "the card's text comes from the Paste control's load; a run that sends by itself reads the copy once")
    }

    /// The switch is read only where automatic sync is offered; where it is not, the version's own value decides.
    /// With the switch on the device's copy goes by itself.
    @Test(arguments: [false, true], [false, true])
    func theDevicesTextReachesAndroidAndAndroidsCopyArrivesOnlyWhereTheRunTakesIt(
        syncOffered: Bool, on: Bool
    ) async throws {
        for withoutSync in [false, true] {
            let rig = try rig(stored: on, syncOffered: syncOffered, withoutSync: withoutSync)
            let run = Run()
            try await begin(rig, run)
            #expect(rig.runtime.clipboard != nil, "the release offers the clipboard: the run has the bridge")
            try await exchange(rig)
            let receives = syncOffered ? on : withoutSync
            #expect(rig.sync.pasteboard.writes.map(\.body.plain) == (receives ? ["from android"] : []))
            #expect(rig.sync.pasteboard.clears == 0)
            #expect(rig.sync.automatic == (syncOffered && on))
            try sendFromTheDevice(rig, automatic: syncOffered && on)
            #expect(rig.sync.pasteboard.writes.map(\.body.plain) == (receives ? ["from android"] : []))
            await finish(rig, run)
        }
    }

    @Test(arguments: [false, true])
    func aSwitchChangedDuringARunChangesNothingUntilTheNextStart(first: Bool) async throws {
        let rig = try rig(stored: first)
        let run = Run()
        try await begin(rig, run)
        let sync = try #require(rig.runtime.clipboard)
        rig.model.setClipboard(!first)
        #expect(rig.model.guest?.clipboard == !first)
        #expect(rig.runtime.clipboard === sync)
        try await exchange(rig)
        #expect(rig.sync.pasteboard.writes.map(\.body.plain) == (first ? ["from android"] : []))
        await finish(rig, run)
        try #require(rig.model.phase == .home)
        let before = rig.sync.pasteboard.writes.count
        let next = Run()
        try await begin(rig, next)
        try await exchange(rig)
        #expect((rig.sync.pasteboard.writes.count > before) == !first, "the next start reads the new choice")
        await finish(rig, next)
    }

    @Test func aReleaseThatDoesNotOfferTheClipboardGivesTheRunNoneEvenWithTheSwitchStored() async throws {
        let rig = try rig(stored: true, offered: false)
        let run = Run()
        try await begin(rig, run)
        #expect(rig.runtime.clipboard == nil)
        #expect(rig.runtime.keyboardMouse.input.gate == nil)
        #expect(rig.model.clipboardPaste == nil)
        await finish(rig, run)
    }

    @Test func aRunStartedWhileIosRefusesTheReadsCopiesNeitherWay() async throws {
        let rig = try rig(stored: true)
        rig.model.clipboardStopped = true
        defer { UserDefaults.standard.removeObject(forKey: ClipboardAccessPreference.stoppedKey) }
        let run = Run()
        try await begin(rig, run)
        #expect(rig.runtime.clipboard != nil, "the card stays")
        #expect(!rig.sync.automatic)
        try await exchange(rig)
        #expect(rig.sync.pasteboard.writes.isEmpty, "Android's copy is not taken")
        try sendFromTheDevice(rig)
        await finish(rig, run)
    }

    @Test func theKeysReachAndroidThroughTheKeyboardAndNeverThroughTheBridge() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        let input = rig.runtime.keyboardMouse.input
        input.isActive = true
        // The keys are typed as they were: the bridge sees none of them and reads nothing.
        input.keyDown(usage: SyncRig.a, alphaShift: false)
        input.keyUp(usage: SyncRig.a)
        input.keyDown(usage: SyncRig.command, alphaShift: false)
        input.keyDown(usage: SyncRig.v, alphaShift: false)
        input.keyUp(usage: SyncRig.v)
        input.keyUp(usage: SyncRig.command)
        #expect(rig.sync.delivered.isEmpty)
        #expect(rig.sync.pasteboard.contentReads == 0)
        await finish(rig, run)
    }

    // MARK: Resignation

    /// The notification path of the application's resignation, with the keyboard in front and a write due: the
    /// clipboard is settled by the notification itself. Nothing is written once the application is inactive, and the
    /// staged copy is written once, on the return.
    @Test func theResignationNotificationSettlesTheClipboardBeforeTheKeyboardLetsGo() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        completeBoot(rig)
        NotificationCenter.default.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        let host = try #require(rig.runtime.clipboard).host!
        #expect(host.currentPhase == .live)
        rig.sync.sync.gateResponderChanged(true)
        rig.sync.connect()
        // The keyboard is in front, as it is in a run the person types in.
        let input = rig.runtime.keyboardMouse.input
        input.isActive = true
        rig.sync.guest.copy("first")
        rig.sync.pump()
        // Inside the write spacing of the first, the second is staged, and its time passes with no timer fired.
        rig.sync.guest.copy("second")
        rig.sync.pump()
        rig.sync.clock.now += 501
        #expect(rig.sync.pasteboard.writes.map(\.body.plain) == ["first"])
        NotificationCenter.default.post(name: UIApplication.willResignActiveNotification, object: nil)
        #expect(host.currentPhase == .away)
        #expect(
            rig.sync.pasteboard.writes.map(\.body.plain) == ["first"],
            "the device's pasteboard was written inside the resignation")
        NotificationCenter.default.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        rig.sync.pump()
        rig.sync.wait(600)
        #expect(rig.sync.pasteboard.writes.map(\.body.plain) == ["first", "second"], "once, on the return")
        await finish(rig, run)
    }

    // MARK: What the person is told

    /// A paste that cannot be made and a tap that went through each reach the model as one notice; the run's end
    /// takes it away without one of its own.
    @Test func aRefusedPasteAndAConfirmedTapEachShowOneNoticeAndTheEndOfTheRunShowsNone() async throws {
        let rig = try rig()
        let run = Run()
        let pace = ClipboardNoticePace()
        pace.attach(to: rig.model)
        try await begin(rig, run)
        let paste = try #require(rig.model.clipboardPaste)
        // Before Android has booted the bridge is not live: a tap has no load and fails (K8).
        #expect(paste.pasteControlActivated() == nil)
        #expect(rig.model.clipboardNotice == .failed)
        #expect(pace.told == [ClipboardWords.pasteFailed])
        completeBoot(rig)
        rig.sync.sync.didBecomeActive()
        rig.sync.sync.gateResponderChanged(true)
        rig.sync.connect()
        let tap = try #require(paste.pasteControlActivated())
        paste.pasteControlLoaded(tapNo: tap, body: ClipboardFrame.Body(plain: "tapped"))
        rig.sync.pump()
        #expect(rig.sync.guest.appliedSets == [ClipboardFrame.Body(plain: "tapped")])
        #expect(rig.model.clipboardNotice == .sent)
        #expect(pace.told == [ClipboardWords.pasteFailed, ClipboardWords.pasteSent], "one notice for each outcome")
        // A tap whose text is still loading when the run ends fails with the run (H5), and says nothing.
        let loading = try #require(paste.pasteControlActivated())
        paste.pasteControlLoading { }
        #expect(loading != tap)
        await finish(rig, run)
        #expect(rig.model.clipboardNotice == nil, "the run is over and takes the notice with it")
        #expect(pace.told.count == 2, "the end of the run says nothing about a paste it took away")
    }

    // MARK: The guest's life

    @Test func theSessionStartsWithTheGuestConnectsAfterBootAndStartsAgainAtARestart() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        let host = try #require(rig.runtime.clipboard).host!
        #expect(host.nextWake == nil, "H0a opens a window and connects nothing: Android has not booted")
        completeBoot(rig)
        #expect(host.nextWake != nil, "H1: the first attempt is due")
        let closes = rig.sync.link.closes
        rig.runtime.guestRestarted(.began(restart: 1))
        #expect(rig.sync.link.closes > closes, "H5: the old guest's connection ends")
        #expect(host.nextWake == nil, "the new guest has not booted")
        rig.runtime.guestRestarted(.booted(restart: 1))
        completeBoot(rig)
        #expect(host.nextWake != nil, "H1 again, for the new boot")
        await finish(rig, run)
    }

    /// Android's clip from before the first connection reaches the device when the device has not copied since the
    /// guest started: the count the bridge took at the guest's start (H0a) is what the echo compares with.
    @Test func anAndroidClipFromBeforeTheFirstConnectionIsWrittenWhenTheDeviceHasNotCopiedSinceTheStart() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        rig.sync.guest.copy("copied on android before the link")
        completeBoot(rig)
        NotificationCenter.default.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        rig.sync.connect()
        rig.sync.wait(600)
        #expect(rig.sync.pasteboard.writes.map(\.body.plain) == ["copied on android before the link"])
        await finish(rig, run)
    }

    @Test func anAndroidClipFromBeforeTheFirstConnectionOfARestartedGuestIsWrittenToo() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        completeBoot(rig)
        NotificationCenter.default.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        rig.sync.connect()
        rig.runtime.guestRestarted(.began(restart: 1))
        rig.runtime.guestRestarted(.booted(restart: 1))
        rig.sync.guest.restartMonitor()
        rig.sync.guest.copy("copied on the restarted android")
        completeBoot(rig)
        rig.sync.connect()
        rig.sync.wait(600)
        #expect(rig.sync.pasteboard.writes.map(\.body.plain) == ["copied on the restarted android"])
        await finish(rig, run)
    }

    /// A copy made on the device after the guest started and before the first echo is newer than any Android clip the
    /// session reports then: the count the bridge took at the guest's start (H0a) says so.
    @Test func aCopyOnTheDeviceAfterTheStartOfTheGuestSurvivesAnOlderAndroidClip() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        rig.sync.pasteboard.copyOnDevice("typed on the device")
        rig.sync.guest.copy("older, on android")
        completeBoot(rig)
        rig.sync.connect()
        rig.sync.wait(600)
        #expect(rig.sync.pasteboard.writes.isEmpty, "Android's older copy replaced the device's newer one")
        await finish(rig, run)
    }

    @Test func aCopyOnTheDeviceAfterARestartOfTheGuestSurvivesAnOlderAndroidClip() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        completeBoot(rig)
        rig.sync.connect()
        rig.runtime.guestRestarted(.began(restart: 1))
        rig.runtime.guestRestarted(.booted(restart: 1))
        rig.sync.pasteboard.copyOnDevice("typed after the restart")
        rig.sync.guest.restartMonitor()
        rig.sync.guest.copy("older, on android")
        completeBoot(rig)
        rig.sync.connect()
        rig.sync.wait(600)
        #expect(rig.sync.pasteboard.writes.isEmpty, "the new session's older clip replaced the device's newer copy")
        await finish(rig, run)
    }

    @Test func theApplicationsEdgesReachTheBridge() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        let host = try #require(rig.runtime.clipboard).host!
        // The run starts in the state the application is in: nothing says it again.
        #expect(host.currentPhase == (UIApplication.shared.applicationState == .active ? .live : .away))
        NotificationCenter.default.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        #expect(host.currentPhase == .live)
        NotificationCenter.default.post(name: UIApplication.willResignActiveNotification, object: nil)
        #expect(host.currentPhase == .away, "H16")
        NotificationCenter.default.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        #expect(host.currentPhase == .live, "H17'")
        await finish(rig, run)
    }

    @Test func theRuntimesPauseControllerReachesTheBridgeAtEveryChangeOfWhetherTheGuestCanBeAsked() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        let pause = rig.runtime.pause
        try #require(pause.guestCanBeAsked, "the run starts with the application in front")
        // No edge of the application and no keyboard update: only the controller's own value changes.
        pause.guestDidEnd()
        #expect(!pause.guestCanBeAsked)
        #expect(rig.sync.link.pauses.last == true, "the run's bridge follows the runtime's controller")
        pause.guestDidStart()
        #expect(pause.guestCanBeAsked)
        #expect(rig.sync.link.pauses.last == false)
        await finish(rig, run)
        let told = rig.sync.link.pauses.count
        // The end of the run takes the bridge off the controller.
        pause.guestDidEnd()
        pause.guestDidStart()
        #expect(rig.sync.link.pauses.count == told)
    }
}
