// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The Clipboard switch of Home: off for a new guest, drawn only where the
/// version offers automatic sync and the release names the clipboard, kept in
/// the guest's stored choices, and read by the start only where it is drawn.
@MainActor
@Suite(.serialized)
struct ClipboardSwitchTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func model(offered: Bool, syncOffered: Bool = true) -> (model: AppModel, driver: StubDriver) {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1
        )
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.hapticsAvailable = false
        model.clipboardOffered = offered
        model.clipboardSyncOffered = syncOffered
        return (model, driver)
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    private func switches(in view: UIView) -> [UISwitch] {
        var found: [UISwitch] = []
        if let control = view as? UISwitch { found.append(control) }
        for child in view.subviews { found += switches(in: child) }
        return found
    }

    private func show(_ model: AppModel, count: Int, in lease: HostWindow.Lease) async throws -> UIHostingController<some View> {
        let controller = UIHostingController(rootView: CapabilitiesSection().environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let drawn = await eventually {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            return switches(in: controller.view).count == count
        }
        try #require(drawn, "the section drew \(switches(in: controller.view).count) switches, not \(count)")
        return controller
    }

    @Test func aNewGuestHasItOffAndNothingIsOfferedWithoutTheRelease() {
        let (model, _) = model(offered: false)
        #expect(model.guest?.clipboard == false)
        #expect(!model.clipboardShownOn)
        #expect(CapabilitiesSection.rows(hapticsAvailable: false, clipboardOffered: model.clipboardOffered)
            == [.location, .microphone, .camera, .localDiscovery])
        #expect(CapabilitiesSection.rows(hapticsAvailable: false, clipboardOffered: true)
            == [.location, .microphone, .camera, .clipboard, .localDiscovery])
    }

    /// What's New shows an entry about the switch only where Home draws it (`WhatsNewFeature.clipboard`).
    @Test func theNoteAboutClipboardFollowsTheSwitch() {
        for (offered, syncOffered) in [(false, true), (true, false), (true, true)] {
            let (model, _) = model(offered: offered, syncOffered: syncOffered)
            #expect(model.whatsNew.showsFeature(.clipboard) == (offered && syncOffered))
        }
    }

    @Test func theSwitchIsTheGuestsChoiceAndIsStored() {
        let (model, driver) = model(offered: true)
        model.setClipboard(true)
        #expect(model.guest?.clipboard == true && model.clipboardShownOn)
        #expect(driver.savedGuest?.clipboard == true)
        // Only the clipboard's own choice changed.
        #expect(model.guest?.camera == false && model.guest?.haptics == true)
        model.setClipboard(false)
        #expect(model.guest?.clipboard == false && !model.clipboardShownOn)
        #expect(driver.savedGuest?.clipboard == false)
    }

    @Test func aReleaseThatDoesNotOfferItLeavesTheStoredChoiceAloneAndShowsItOff() {
        var guest = Guest.fresh(on: host)
        guest.clipboard = true
        let (model, driver) = model(offered: false)
        model.guest = guest
        // The stored choice stays for the release that offers it; it is not shown as on.
        #expect(!model.clipboardShownOn)
        model.setClipboard(false)
        #expect(model.guest?.clipboard == true)
        #expect(driver.savedGuest == nil)
    }

    @Test func theRowIsBetweenCameraAndHapticsWhereItIsOfferedAndItsSwitchWorks() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (offered, driver) = model(offered: true)
        offered.hapticsAvailable = true
        let controller = try await show(offered, count: 6, in: lease)
        // Location, Microphone, Camera, Clipboard, Wi-Fi devices, then Haptics.
        let all = switches(in: controller.view)
        let clipboard = all[3]
        #expect(!clipboard.isOn)
        clipboard.setOn(true, animated: false)
        clipboard.sendActions(for: .valueChanged)
        #expect(await eventually { offered.guest?.clipboard == true })
        #expect(driver.savedGuest?.clipboard == true)
        #expect(switches(in: controller.view).map(\.isOn) == [false, false, false, true, false, true])
        let (absent, _) = model(offered: false)
        absent.hapticsAvailable = true
        let other = try await show(absent, count: 5, in: lease)
        #expect(switches(in: other.view).count == 5)
    }

    @Test func aVersionWithoutAutomaticSyncHasNoRowAndLeavesTheStoredChoiceAlone() async throws {
        var guest = Guest.fresh(on: host)
        guest.clipboard = true
        let (model, driver) = model(offered: true, syncOffered: false)
        model.guest = guest
        model.hapticsAvailable = true
        #expect(!model.clipboardRowShown && !model.clipboardShownOn)
        #expect(
            CapabilitiesSection.rows(hapticsAvailable: false, clipboardOffered: model.clipboardRowShown)
                == [.location, .microphone, .camera, .localDiscovery])
        model.setClipboard(false)
        #expect(model.guest?.clipboard == true && driver.savedGuest == nil)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        _ = try await show(model, count: 5, in: lease)
    }

    @Test func thisVersionDrawsTheRowWhereTheReleaseNamesTheClipboard() {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1
        )
        #expect(!model.clipboardRowShown)
        model.clipboardOffered = true
        #expect(model.clipboardRowShown && !model.clipboardShownOn, "off until the person turns it on")
        #expect(model.clipboardReceivesAndroidCopies(switchOn: true))
        #expect(!model.clipboardReceivesAndroidCopies(switchOn: false))
    }

    @Test func theStartReadsTheChoiceOnlyWhereSyncIsOffered() {
        for choice in [false, true] {
            for withoutSync in [false, true] {
                #expect(
                    ClipboardFeature.receivesAndroidCopies(switchOn: choice, syncOffered: true, withoutSync: withoutSync)
                        == choice)
                #expect(
                    ClipboardFeature.receivesAndroidCopies(switchOn: choice, syncOffered: false, withoutSync: withoutSync)
                        == withoutSync)
            }
        }
    }

    /// The switch and its title alone: the sentence about copying stands on the setup sheet's last screen, not in the
    /// row.
    @Test func theSwitchHasNoNoteUnderItsTitle() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (offered, _) = model(offered: true)
        offered.hapticsAvailable = true
        let controller = try await show(offered, count: 6, in: lease)
        #expect(ClipboardWords.title == "Clipboard")
        var labels: [String] = []
        let drawn = await eventually {
            labels = ScreenTree.labels(in: controller.view)
            return labels.contains { $0.contains(ClipboardWords.title) }
        }
        #expect(drawn, "\(labels)")
        #expect(!labels.contains { $0.contains(ClipboardWords.setupWorks) }, "\(labels)")
    }
}
