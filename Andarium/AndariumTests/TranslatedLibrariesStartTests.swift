// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// What a start does about the translated libraries (AOT), and that Home has
/// no control for them: a build that carries the framework starts every
/// Android with them, whichever engine the start runs on, and only an
/// automation launch that states `ANDARIUM_AOT=0` keeps them out.
@MainActor
@Suite(.serialized)
struct TranslatedLibrariesStartTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func fixture(
        carried: Bool, jit: Bool = true, highRefresh: Bool = false
    ) -> (model: AppModel, driver: StubDriver) {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1
        )
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.jitAvailable = jit
        model.translatedLibrariesAvailable = carried
        if highRefresh {
            // A screen that shows 120 frames a second is offered "120 Hz".
            model.statedNativeScale = 3
            model.statedDisplayPoints = CGSize(width: 402, height: 778)
            model.screenDidChange(nativeScale: 3, maximumFramesPerSecond: 120)
            model.displayPointsDidChange(CGSize(width: 402, height: 778))
            model.launchApplied = true
        }
        return (model, driver)
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    /// The switches under `view`, top to bottom.
    private func switches(in view: UIView) -> [UISwitch] {
        var found: [UISwitch] = []
        func walk(_ node: UIView) {
            if let control = node as? UISwitch { found.append(control) }
            for child in node.subviews { walk(child) }
        }
        walk(view)
        return found.sorted {
            $0.convert($0.bounds, to: view).minY < $1.convert($1.bounds, to: view).minY
        }
    }

    /// Every accessibility node under `node`.
    private func nodes(in node: NSObject, depth: Int = 0) -> [NSObject] {
        guard depth < 64 else { return [] }
        var children = (node.accessibilityElements ?? []).compactMap { $0 as? NSObject }
        if let view = node as? UIView { children += view.subviews }
        return [node] + children.flatMap { nodes(in: $0, depth: depth + 1) }
    }

    /// Hosts the section the rows are in, on the application's window at a
    /// phone's width. A section that is not there draws nothing, so the caller
    /// says how many switches to wait for, and an absent one is given the time
    /// it would take to appear.
    private func hosted(
        _ model: AppModel, switches count: Int, in lease: HostWindow.Lease
    ) async throws -> UIHostingController<some View> {
        let controller = UIHostingController(rootView: HomePerformanceSection().environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let drawn = await eventually {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            return switches(in: controller.view).count == count
        }
        let seen = switches(in: controller.view).count
        try #require(drawn, "the section drew \(seen) switches, not \(count); is ApplicationAccessibilityEnabled on?")
        if count == 0 {
            // Give a section that should not be there the time it would take.
            try? await Task.sleep(for: .milliseconds(400))
            controller.view.layoutIfNeeded()
            #expect(switches(in: controller.view).isEmpty)
        }
        return controller
    }

    @Test func aFreshModelKeepsNothingOutAndCarriesNoFramework() {
        let fresh = fixture(carried: false).model
        #expect(!fresh.translatedLibrariesKeptOut)
        #expect(!fresh.translatedLibrariesAvailable)
        #expect(fresh.translatedLibrariesStart().word == .unavailable)
    }

    @Test func homeHasNoControlForTheLibrariesInABuildThatCarriesThem() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        // JIT's status alone has no switch, and the framework adds none.
        _ = try await hosted(fixture(carried: true).model, switches: 0, in: lease)
        // With "120 Hz" offered its switch is the only one, and nothing is
        // labelled as the libraries.
        let controller = try await hosted(fixture(carried: true, highRefresh: true).model, switches: 1, in: lease)
        #expect(await eventually { labels(in: controller.view).contains { $0.hasSuffix(", 120 Hz") } })
        let all = labels(in: controller.view)
        #expect(!all.contains { $0.hasPrefix("AOT") || $0.contains("Translated system libraries") }, "\(all)")
        // A build that carries them and has neither of the other groups has
        // no section.
        let (bare, _) = fixture(carried: true, jit: false)
        let empty = try await hosted(bare, switches: 0, in: lease)
        #expect(!labels(in: empty.view).contains("Performance"))
    }

    /// The accessibility labels under `view`, in the order the nodes come.
    private func labels(in view: UIView) -> [String] {
        view.setNeedsLayout()
        view.layoutIfNeeded()
        return nodes(in: view).compactMap(\.accessibilityLabel)
    }

    @Test func aStartThatCouldNotUseTheJitLeavesTheLibrariesAlone() {
        let (model, driver) = fixture(carried: true)
        driver.debuggerAttached = true
        model.jit.region = .prepared
        #expect(model.translatedLibrariesStart().word == .on)
        // A debugger that failed, and the guest changed after it prepared: the
        // libraries are what they were.
        model.jit.region = .failed
        #expect(model.jitStatus.state == .failed)
        #expect(model.translatedLibrariesStart().word == .on)
        model.jit.region = .unprepared
        #expect(model.translatedLibrariesStart().word == .on)
    }

    @Test func theBootRequestKeepsTheReleaseOutOnlyForALaunchThatKeepsTheLibrariesOutInABuildThatCarriesThem() {
        func field(_ model: AppModel?) -> UInt32 {
            LiveRuntime.aotDisabled(for: LiveRuntime.translatedLibrariesStart(of: model))
        }
        let (carried, _) = fixture(carried: true)
        #expect(field(carried) == 0)
        carried.translatedLibrariesKeptOut = true
        #expect(field(carried) == 1)
        // Both engines use them: the JIT being prepared leaves it as it is.
        carried.jit.region = .prepared
        #expect(field(carried) == 1)
        carried.translatedLibrariesKeptOut = false
        #expect(field(carried) == 0)
        // A build without the framework launches as it always did, and so does
        // a start with no model.
        let (bare, _) = fixture(carried: false)
        bare.translatedLibrariesKeptOut = true
        #expect(field(bare) == 0)
        #expect(field(nil) == 0)
    }

    @Test func aStartStatesTheReleaseUnlessAnAutomationLaunchKeepsTheLibrariesOutInABuildThatCarriesThem() {
        let (carried, _) = fixture(carried: true)
        #expect(carried.translatedLibrariesStart().statesRelease)
        #expect(carried.translatedLibrariesStart().word == .on)
        carried.translatedLibrariesKeptOut = true
        #expect(!carried.translatedLibrariesStart().statesRelease)
        #expect(carried.translatedLibrariesStart().word == .off)

        // A build without the framework launches as it always did.
        let (bare, _) = fixture(carried: false)
        bare.translatedLibrariesKeptOut = true
        #expect(bare.translatedLibrariesStart().statesRelease)
        #expect(bare.translatedLibrariesStart().word == .unavailable)
    }
}
