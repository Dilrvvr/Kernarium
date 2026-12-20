// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// What the person sees for each way Android can fail to start, as the screens say it today, so that a change
/// of words or routing shows as a failing row: the failure screen of a start that never reached the runtime
/// (the disk, the display, the runtime library, a memory the host does not admit), of every status the
/// runtime returns, and the card of a device with no Metal 4. Where two causes share a screen, both rows pin
/// the same words.
@MainActor
@Suite(.serialized)
struct StartFailureScreensTests {
    private func model(runsGuestGraphics: Bool = true) -> (AppModel, StubDriver) {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40 * Limits.bytesPerGiB, runsGuestGraphics: runsGuestGraphics)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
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
    private static let couldNotStart = "The virtual machine could not start"
    private static let again = "To start it again, close Andarium in the App Switcher and open it again."

    // MARK: A status the runtime returned

    /// The runtime's statuses all land on one screen: the guest "stopped unexpectedly", and the status is the
    /// report's only word of the cause. (C11 library out of memory, C16 and C17 disk, release or GPU pool,
    /// C18 per-boot setup, C19 engine or translated libraries, C20 the kernel loader, C21 a kernel that
    /// returned.)
    @Test func everyRuntimeStatusIsAGuestThatStoppedAndNamesOnlyItsStatus() {
        for (cause, status): (String, Int32) in [
            ("C11", -2), ("C16/C17", -1), ("C19", -3), ("C18", -4), ("C20", 126), ("C21", 7), ("signal", -11),
        ] {
            let (model, _) = model()
            model.runEnded(
                LiveRuntime.runEnd(result: status, memoryMiB: 2560, stoppedByUser: false), uptimeSeconds: 30)
            #expect(model.phase == .failed, "\(cause)")
            let words = EndWords(model.runEnd, leastOfferedMiB: 1536)
            #expect(words.headline == Self.stopped, "\(cause)")
            #expect(words.advice == Self.again, "\(cause)")
            #expect(words.fix == nil, "\(cause)")
            #expect(model.runReport.contains("Virtual machine ended: runtime result \(status)"), "\(cause): \(model.runReport)")
        }
    }

    /// The restart loop the guard stopped (C27): its own words in the report, the same headline.
    @Test func aRestartLoopTheGuardStoppedSaysSoInTheReport() {
        let (model, _) = model()
        model.runEnded(
            LiveRuntime.runEnd(
                result: Int32(KERNARIUM_RUNTIME_RESULT_RESTART_LOOP), memoryMiB: 2560, stoppedByUser: false),
            uptimeSeconds: 12)
        #expect(model.phase == .failed)
        #expect(EndWords(model.runEnd, leastOfferedMiB: 1536).headline == Self.stopped)
        #expect(model.runReport.contains("the virtual machine kept restarting"))
    }

    // MARK: A start that never reached the runtime

    /// The ends of the start itself (C13 the disk could not be prepared, C14 the display was not ready, C15
    /// the runtime library did not load, C09 a size the host does not admit) all say the machine could not
    /// start, and the report names which. The screen is the real one, over a model the run ended.
    @Test func aStartThatNeverReachedTheRuntimeShowsCouldNotStartAndNamesItsCauseInTheReport() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let rows: [(String, String, Int?)] = [
            ("C13", "the disk could not be prepared: The file couldn’t be saved.", nil),
            ("C14", "the display is not ready", nil),
            ("C15", "the runtime could not be loaded", nil),
            ("C09", MemoryRefusal.reason(memoryMiB: 2560, ceilingMiB: 2048), 2560),
        ]
        for (cause, failure, refused) in rows {
            let (model, _) = model()
            let controller = home(model, in: lease)
            model.runEnded(
                RunEnd(result: -1, startFailure: failure, memoryRefusedMiB: refused, beforeRuntime: true),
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
            let advice = refused == nil ? Self.again : "This device couldn’t give it 2.5 GiB of memory."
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
