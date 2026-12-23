// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import GuestHostCore
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// What the person sees for each way Android can fail to start, so that a change of words or routing shows
/// as a failing row: the failure screen's card of every cause (the disk, the display, the runtime library,
/// memory, the statuses the runtime returns, root), and the card of a device with no Metal 4. Where two causes
/// share a card, both rows pin the same words.
@MainActor
@Suite(.serialized)
struct StartFailureScreensTests {
    private func model(
        runsGuestGraphics: Bool = true, entitlements: MemoryEntitlements = .notApplicable,
        installation: Installation = .standalone, guest: Bool = true
    ) -> (AppModel, StubDriver) {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40 * Limits.bytesPerGiB, runsGuestGraphics: runsGuestGraphics,
            memoryEntitlements: entitlements, installation: installation)
        let model = AppModel(
            guest: guest ? Guest.fresh(on: host) : nil, host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: Limits.firstStartReserveBytes)
        model.launchApplied = true
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.refreshPlan()
        model.phase = .home
        return (model, driver)
    }

    private func home(_ model: AppModel, in lease: HostWindow.Lease) -> UIViewController {
        let controller = AndariumHostingController(
            rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
        lease.window.rootViewController = controller
        return controller
    }

    private func eventually<Found>(_ look: () -> Found?) async -> Found? {
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline {
            if let found = look() { return found }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return look()
    }

    /// An element whose label carries `words`, with no-break spaces read as spaces.
    private func element(containing words: String, in node: NSObject) -> NSObject? {
        ScreenTree.nodes(in: node).first {
            $0.accessibilityLabel?.replacingOccurrences(of: "\u{A0}", with: " ").contains(words) == true
        }
    }

    private static let stopped = "The virtual machine stopped unexpectedly"
    private static let noSystem =
        "Install Andarium again to set up a virtual machine. Any existing virtual machine is erased if you delete Andarium first."
    private static let couldNotStart = "The virtual machine could not start"
    private static let again = "To start it again, close Andarium in the App Switcher and open it again."
    private static let outOfMemory =
        "This device ran out of memory while starting. Close other apps, then close Andarium in the App Switcher and open it again."
    private static let setupFailed =
        "Android couldn’t get ready to start. Close Andarium in the App Switcher and open it again."
    private static let unsupportedSetup =
        "This version of Andarium can’t run the virtual machine with its current setup. Update Andarium, or install it again. Your virtual machine is erased if you delete Andarium first."
    private static let screenNotReady =
        "The screen wasn’t ready in time. Close Andarium in the App Switcher and open it again."

    // MARK: How the app was installed

    /// An installation another application hosts, and one of its own, which the notes of a missing capability tell
    /// apart; the launch states which this process is.
    @Test func theAppSaysHowItWasInstalled() {
        #if !ALTSTORE
        #expect(AppEntry.installation(hosted: false) == .standalone)
        #expect(AppEntry.installation(hosted: true) == .hosted)
        #endif
        #expect(AppEntry.hostDevice().installation == AppEntry.installation(hosted: HostedRun.current))
    }

    // MARK: A status the runtime returned

    /// The library's own statuses (C11 out of memory, C16 and C17 disk, release or GPU pool, C18 per-boot setup,
    /// C19 engine or translated libraries) are a start that failed until Android booted, each with its own words
    /// but C16 and C17, and a guest that stopped after it. The loader's status (C20) before the kernel ran is a damaged copy, and a kernel that returned
    /// (C21) or a signal is a guest that stopped. The report names the status in every row.
    @Test func theRuntimesStatusesSayWhetherAndroidEverStarted() {
        let damaged = "This copy of Andarium couldn’t load what it needs. Installing Andarium again may help. Your virtual machine is erased if you delete Andarium first."
        for (cause, status, boot, headline, advice): (String, Int32, BootMilestone, String, String) in [
            ("C11", -2, .kernelRunning, Self.couldNotStart, Self.outOfMemory),
            ("C16/C17", -1, .starting, Self.couldNotStart, Self.again),
            ("C19", -3, .starting, Self.couldNotStart, Self.unsupportedSetup),
            ("C18", -4, .androidStarting, Self.couldNotStart, Self.setupFailed),
            ("C11 later", -2, .ready, Self.stopped, Self.again),
            ("C20", 126, .starting, Self.couldNotStart, damaged),
            ("C20 later", 126, .ready, Self.stopped, Self.again),
            ("C21", 7, .starting, Self.stopped, Self.again),
            ("signal", -11, .starting, Self.stopped, Self.again),
        ] {
            let (model, _) = model()
            model.runEnded(
                LiveRuntime.runEnd(result: status, memoryMiB: 2560, stoppedByUser: false, boot: boot),
                uptimeSeconds: 30)
            #expect(model.phase == .failed, "\(cause)")
            let words = EndWords(model.runEnd, leastOfferedMiB: 1536)
            #expect(words.headline == headline, "\(cause)")
            #expect(words.advice == advice, "\(cause)")
            #expect(!words.howToFix, "\(cause)")
            #expect(model.runReport.contains("Virtual machine ended: runtime result \(status)"), "\(cause): \(model.runReport)")
        }
    }

    // MARK: The cards on the screen

    /// Every card of the failure screen, over the real screen: its headline, its words, and whether it offers
    /// How to fix, which opens the sideloading notes. The numbers are the cards of the study's words.
    @Test func everyCardIsOnTheScreenWithItsWordsAndButtons() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let unsigned = MemoryEntitlements(increasedMemoryLimit: .missing, extendedVirtualAddressing: .missing)
        let unreadable = MemoryEntitlements(increasedMemoryLimit: .unknown, extendedVirtualAddressing: .unknown)
        func runtime(_ result: Int32, boot: BootMilestone = .starting, memoryMiB: Int = 2560) -> RunEnd {
            LiveRuntime.runEnd(result: result, memoryMiB: memoryMiB, stoppedByUser: false, boot: boot)
        }
        func host(_ failure: String, cause: StartCause? = nil) -> RunEnd {
            RunEnd(result: -1, startFailure: failure, beforeRuntime: true, cause: cause)
        }
        func refused(_ mib: Int) -> RunEnd {
            RunEnd(
                result: -1, startFailure: MemoryRefusal.reason(memoryMiB: mib, ceilingMiB: 0),
                memoryRefusedMiB: mib, beforeRuntime: true)
        }
        let damaged = "This copy of Andarium couldn’t load what it needs. Installing Andarium again may help. Your virtual machine is erased if you delete Andarium first."
        let files =
            "Its files couldn’t be prepared. Close Andarium in the App Switcher and open it again. If it happens again, restore a snapshot or erase the virtual machine."
        let space =
            "Free up space in Settings › General › iPhone Storage, then close Andarium in the App Switcher and open it again."
        let noRoom =
            "This device couldn’t make enough memory room for the virtual machine. Closing other apps or installing Andarium again with its memory capabilities may help. Your virtual machine is erased if you delete Andarium first."
        let atLeast =
            "This device couldn’t give it enough memory. Closing other apps, or reopening Andarium and choosing fewer processors or turning off Camera, may help."
        let camera =
            "Camera and the virtual machine need more graphics memory than this device allows. Close Andarium in the App Switcher, reopen it and turn off Camera in Capabilities or lower memory with Edit under Virtual machine."
        let paused =
            "Root has been paused for the next start. Close Andarium in the App Switcher and open it again to choose how to start."
        let loop =
            "Close Andarium in the App Switcher and open it again. If it happens again, restore a snapshot or erase the virtual machine."
        struct Row {
            let card: String
            let end: RunEnd
            let headline: String
            let advice: String
            var howToFix = false
            var entitlements = MemoryEntitlements.notApplicable
            var installation = Installation.standalone
            var rooted = false
        }
        let least = MemoryPolicy(maximumsMiB: [4096]).minimumMiB(vCPUs: 1)
        let rows: [Row] = [
            Row(
                card: "K02 library", end: host("the runtime could not be loaded", cause: .damagedApp),
                headline: Self.couldNotStart, advice: damaged),
            Row(card: "K02 loader", end: runtime(126), headline: Self.couldNotStart, advice: damaged),
            Row(
                card: "K02 runtime", end: runtime(Int32(KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED)),
                headline: Self.couldNotStart, advice: damaged),
            Row(
                card: "K04", end: host("the disk could not be prepared: x", cause: .unpreparedFiles),
                headline: Self.couldNotStart, advice: files),
            Row(
                card: "K04 runtime", end: runtime(Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE)),
                headline: Self.couldNotStart, advice: files),
            Row(
                card: "K06", end: host("the disk could not be prepared: x", cause: .noSpace),
                headline: "Not enough free space", advice: space),
            Row(
                card: "K06 runtime", end: runtime(Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE)),
                headline: "Not enough free space", advice: space),
            Row(card: "K09", end: refused(0), headline: Self.couldNotStart, advice: noRoom),
            Row(
                card: "K09 unsigned", end: refused(0), headline: Self.couldNotStart, advice: noRoom, howToFix: true,
                entitlements: unreadable),
            Row(
                card: "K09 PAL", end: refused(0), headline: Self.couldNotStart, advice: noRoom,
                entitlements: unreadable, installation: .altStorePAL),
            Row(card: "K10", end: refused(least), headline: Self.couldNotStart, advice: atLeast),
            Row(
                card: "K11", end: runtime(Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_CAMERA_GPU_MEMORY)),
                headline: Self.couldNotStart, advice: camera),
            Row(
                card: "K12", end: runtime(Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE)),
                headline: Self.couldNotStart,
                advice: paused, rooted: true),
            Row(
                card: "K13", end: runtime(Int32(KERNARIUM_RUNTIME_RESULT_RESTART_LOOP)),
                headline: "The virtual machine kept restarting", advice: loop),
            Row(card: "K14", end: runtime(-1), headline: Self.couldNotStart, advice: Self.again),
            Row(card: "C11", end: runtime(-2), headline: Self.couldNotStart, advice: Self.outOfMemory),
            Row(card: "C18", end: runtime(-4), headline: Self.couldNotStart, advice: Self.setupFailed),
            Row(card: "C19", end: runtime(-3), headline: Self.couldNotStart, advice: Self.unsupportedSetup),
            Row(
                card: "C14", end: host("the display is not ready", cause: .screenNotReady),
                headline: Self.couldNotStart, advice: Self.screenNotReady),
            Row(
                card: "sideload", end: refused(2560), headline: "Installed without Increased Memory Limit",
                advice: "The virtual machine couldn’t get 2.5 GiB of memory.", howToFix: true, entitlements: unsigned),
            Row(
                card: "K07", end: refused(2560), headline: "Installed without Increased Memory Limit",
                advice: "inside this host app", howToFix: true, entitlements: unsigned, installation: .hosted),
            Row(
                card: "K08", end: refused(2560), headline: "Installed without Increased Memory Limit",
                advice: "Update Andarium in AltStore PAL, or install it again.", entitlements: unsigned,
                installation: .altStorePAL),
        ]
        for row in rows {
            let (model, _) = model(entitlements: row.entitlements, installation: row.installation)
            if row.rooted { model.guest?.root.on = true }
            var opened: [URL] = []
            model.openAddress = { opened.append($0) }
            let controller = home(model, in: lease)
            model.runEnded(row.end, uptimeSeconds: nil)
            #expect(model.phase == .failed, "\(row.card)")
            let headline = await eventually { element(containing: row.headline, in: controller.view) }
            #expect(
                headline != nil,
                "\(row.card): the failure screen is not up: is application accessibility on in this Simulator?")
            #expect(element(containing: row.advice, in: controller.view) != nil, "\(row.card): the words")
            #expect(element(containing: "Copy report", in: controller.view) != nil, "\(row.card)")
            let fix = ScreenTree.button(labelled: "How to fix", in: controller.view)
            #expect((fix != nil) == row.howToFix, "\(row.card): How to fix")
            if let fix, row.howToFix {
                #expect(fix.accessibilityActivate(), "\(row.card)")
                let page = await eventually { opened.first }
                #expect(page == EntitlementNotice.guideURL(in: InfoSheet.projectURL), "\(row.card)")
            }
        }
    }

    // MARK: A start that never reached the runtime

    /// The ends of the start itself (C13 the disk could not be prepared, C14 the display was not ready, C15
    /// the runtime library did not load, C09 a size the host does not admit) all say the machine could not
    /// start, each with the words of its cause, and the report names which. The screen is the real one, over a
    /// model the run ended.
    @Test func aStartThatNeverReachedTheRuntimeShowsCouldNotStartAndNamesItsCauseInTheReport() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let rows: [(String, String, Int?, StartCause?, String)] = [
            (
                "C13", "the disk could not be prepared: The file couldn’t be saved.", nil, .unpreparedFiles,
                "Its files couldn’t be prepared."
            ),
            ("C14", "the display is not ready", nil, .screenNotReady, Self.screenNotReady),
            ("C15", "the runtime could not be loaded", nil, .damagedApp, "couldn’t load what it needs"),
            (
                "C09", MemoryRefusal.reason(memoryMiB: 2560, ceilingMiB: 2048), 2560, nil,
                "This device couldn’t give it 2.5 GiB of memory."
            ),
        ]
        for (cause, failure, refused, startCause, advice) in rows {
            let (model, _) = model()
            let controller = home(model, in: lease)
            model.runEnded(
                RunEnd(
                    result: -1, startFailure: failure, memoryRefusedMiB: refused, beforeRuntime: true,
                    cause: startCause),
                uptimeSeconds: nil)
            #expect(model.phase == .failed, "\(cause)")
            let headline = await eventually { element(containing: Self.couldNotStart, in: controller.view) }
            #expect(
                headline != nil,
                "\(cause): the failure screen is not up: is application accessibility on in this Simulator?")
            #expect(element(containing: Self.stopped, in: controller.view) == nil, "\(cause)")
            #expect(
                element(containing: "Virtual machine ended: it could not start (\(failure))", in: controller.view) != nil,
                "\(cause): the report does not name the cause")
            #expect(element(containing: "Copy report", in: controller.view) != nil, "\(cause)")
            #expect(element(containing: advice, in: controller.view) != nil, "\(cause): the advice")
        }
    }

    /// A start no runtime reached leaves nothing running: the plan the model offers next is the plan it
    /// had, and Stop at the screen is no stop of a guest.
    @Test func aStartThatNeverReachedTheRuntimeIsNoStopOfAGuest() {
        let (model, _) = model()
        model.runEnded(
            RunEnd(result: -1, startFailure: "the display is not ready", beforeRuntime: true), uptimeSeconds: nil)
        #expect(!model.runEnd.stoppedByUser)
        #expect(!model.runEnd.restartedInALoop)
        #expect(model.runEnd.beforeRuntime)
    }

    // MARK: Home where a copy cannot start, and after Andarium crashed

    /// A copy with no system says under its switched-off Start what to do; a copy with its system says nothing.
    @Test(arguments: [true, false])
    func homeSaysWhyStartIsOffForACopyWithNoSystem(carriesNoSystem: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _) = model()
        model.carriesNoSystem = carriesNoSystem
        let controller = home(model, in: lease)
        let start = await eventually { ScreenTree.button(labelled: "Start", in: controller.view) }
        #expect(start != nil, "Home is up: is application accessibility on in this Simulator?")
        #expect(start?.accessibilityTraits.contains(.notEnabled) == carriesNoSystem)
        let why = element(containing: Self.noSystem, in: controller.view)
        #expect((why != nil) == carriesNoSystem)
    }

    /// And on Welcome, under its switched-off Set up virtual machine.
    @Test(arguments: [true, false])
    func welcomeSaysWhySetUpIsOffForACopyWithNoSystem(carriesNoSystem: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _) = model(guest: false)
        model.carriesNoSystem = carriesNoSystem
        let controller = home(model, in: lease)
        let setUp = await eventually { ScreenTree.button(labelled: "Set up virtual machine", in: controller.view) }
        #expect(setUp != nil, "Welcome is up")
        #expect(setUp?.accessibilityTraits.contains(.notEnabled) == carriesNoSystem)
        let why = element(containing: Self.noSystem, in: controller.view)
        #expect((why != nil) == carriesNoSystem)
    }

    #if FEEDBACK_MAIL
    /// The card after Andarium's own crash asks for feedback where the build can send it, with a button that opens
    /// the sheet, and only says what happened where it cannot.
    @Test(arguments: [true, false])
    func theCrashCardAsksForFeedbackWhereItCanBeSent(receiver: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _) = model()
        model.feedbackServices.address = { receiver ? "feedback@example.com" : nil }
        var slot = "uml-session 9\nmemory at 1\n"
        slot += String(repeating: " ", count: 255 - slot.utf8.count) + "\n"
        let crashed = try #require(SessionRecord(text: slot + "state ended\nend host-fault\nstatus 11\npid 9\n"))
        model.notice = .sessionEnded(try #require(crashed.notice(endedOutOfForeground: false)))
        let controller = home(model, in: lease)
        let what = "Andarium stopped on an error of its own while Android was running."
        let card = await eventually { element(containing: what, in: controller.view) }
        #expect(card != nil, "Home's card: is application accessibility on in this Simulator?")
        #expect((element(containing: "Sending feedback helps fix it.", in: controller.view) != nil) == receiver)
        // The card's words and its button are one element: from iOS 27 the button's words are in its label, and
        // before that the button is a custom action of it.
        let action = card.flatMap { ScreenTree.actionNamed("Send feedback", of: $0) }
        let label = element(containing: "Send feedback", in: controller.view)
        #expect((action != nil || label != nil) == receiver)
        if receiver {
            if let action {
                #expect(action.actionHandler?(action) == true)
            } else {
                #expect(label?.accessibilityActivate() == true)
            }
            #expect(await eventually { model.feedbackSheetOpen ? true : nil } == true)
        }
    }
    #endif

    // MARK: A chip without Metal 4

    /// C01: Home says what the chip lacks, Start is off, and a start that arrives anyway (a launch's, a
    /// keyboard's) names the requirement in an alert and begins nothing.
    @Test func aDeviceWithNoMetal4SaysSoAndStartsNothing() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, driver) = model(runsGuestGraphics: false)
        let controller = home(model, in: lease)
        let card = await eventually { element(containing: DeviceRequirement.title, in: controller.view) }
        #expect(card != nil, "Home is up: is application accessibility on in this Simulator?")
        #expect(
            element(containing: DeviceRequirement.explanation(deviceName: "iPhone"), in: controller.view) != nil)
        let start = try #require(ScreenTree.button(labelled: "Start", in: controller.view))
        #expect(start.accessibilityTraits.contains(.notEnabled))
        model.start(.normal)
        #expect(model.alert?.title == DeviceRequirement.title)
        #expect(model.alert?.message == DeviceRequirement.explanation(deviceName: "iPhone"))
        #expect(driver.begun.isEmpty)
        #expect(model.phase == .home)
    }
}
