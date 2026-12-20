// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// What a start refused for want of space, and a copy with no system to run,
/// do on Home: the figure Home warns with, the figure the alert names and the
/// figure the start verdict asks for are one number, and a start that no
/// runtime could run is not offered.
@MainActor
@Suite(.serialized)
struct FailedStartRoutingTests {
    private static let gib = Limits.bytesPerGiB

    private func host(freeBytes: UInt64) -> HostDevice {
        HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: freeBytes)
    }

    private func model(
        plan: StartPlan = .normal, freeBytes: UInt64 = 40 * FailedStartRoutingTests.gib, guest: Bool = true
    ) -> (AppModel, StubDriver) {
        let host = host(freeBytes: freeBytes)
        let model = AppModel(
            guest: guest ? Guest.fresh(on: host) : nil, host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                appVersion: "1"),
            capabilities: .device, createRequirementBytes: Limits.firstStartReserveBytes)
        model.launchApplied = true
        let driver = StubDriver(plan: plan)
        model.driver = driver
        model.refreshPlan()
        model.phase = .home
        return (model, driver)
    }

    // MARK: The reserve a start needs

    /// A first start writes the most, so it asks for the first-start reserve: at 2 GiB free it is refused,
    /// and the alert names the 3 GiB that refused it.
    @Test func aFirstStartAtTwoGiBFreeIsRefusedWithTheFirstStartReserve() {
        let (model, driver) = model(plan: .firstStart, freeBytes: 2 * Self.gib)
        model.start(.normal)
        #expect(model.startBlocked)
        #expect(model.startBlockedNeededBytes == Limits.firstStartReserveBytes)
        #expect(driver.begun.isEmpty)
        #expect(model.phase == .home)
    }

    @Test func aStartOfWrittenDataAtTwoGiBFreeStartsAndNeedsOnlyItsOwnReserve() {
        let (model, driver) = model(plan: .normal, freeBytes: 2 * Self.gib)
        model.start(.normal)
        #expect(!model.startBlocked)
        #expect(driver.begun.count == 1)
        let (short, refused) = self.model(plan: .normal, freeBytes: Limits.startReserveBytes - 1)
        short.start(.normal)
        #expect(short.startBlocked)
        #expect(short.startBlockedNeededBytes == Limits.startReserveBytes)
        #expect(refused.begun.isEmpty)
    }

    /// Home warns by the figure the next start asks, at the edge of each plan's reserve: the warning and the
    /// refusal are never apart.
    @Test(arguments: [
        StartPlan.firstStart, .normal, .update(from: "r1", to: "r2"),
        .unfinishedUpdate(to: "r2", canRetry: true, canRestore: true),
    ])
    func homeWarnsExactlyWhereTheNextStartIsRefused(plan: StartPlan) {
        let edge = plan.startReserveBytes
        for free in [edge - 1, edge, edge + 1, 0, Limits.firstStartReserveBytes, 40 * Self.gib] {
            let (model, driver) = model(plan: plan, freeBytes: free)
            let refused = model.lifecycle.startVerdict(.normal, host: model.host, plan: model.plan)
            let refusedForSpace: Bool
            if case .lowSpace = refused { refusedForSpace = true } else { refusedForSpace = false }
            #expect(model.lowSpace == refusedForSpace, "\(plan) at \(free) bytes free")
            #expect(model.nextStartReserveBytes == plan.startReserveBytes)
            if refusedForSpace, plan.allowsStart(.normal) {
                model.start(.normal)
                #expect(model.startBlocked && model.startBlockedNeededBytes == model.nextStartReserveBytes)
                #expect(driver.begun.isEmpty)
            }
        }
    }

    /// Where no guest exists the Set Up that comes would start it for the first time.
    @Test func withNoGuestYetHomeWarnsByTheFirstStartReserve() {
        let (model, _) = model(freeBytes: 2 * Self.gib, guest: false)
        #expect(model.nextStartReserveBytes == Limits.firstStartReserveBytes)
        #expect(model.lowSpace)
        #expect(!self.model(freeBytes: 4 * Self.gib, guest: false).0.lowSpace)
    }

    // MARK: A copy with no system

    /// The launch made no runtime for a copy with no usable system: a start would only act out a boot as the
    /// preview does, so it is not made, and neither is the guest Set Up would create.
    @Test func aCopyWithNoSystemStartsNothingAndCreatesNothing() async throws {
        let (model, driver) = model()
        model.carriesNoSystem = true
        model.start(.normal)
        model.start(.recovery)
        #expect(model.phase == .home)
        #expect(driver.begun.isEmpty)
        let (fresh, _) = self.model(guest: false)
        fresh.carriesNoSystem = true
        fresh.create(Guest.fresh(on: fresh.host))
        try await Task.sleep(for: .milliseconds(100))
        #expect(fresh.guest == nil, "no guest was made")
        #expect(fresh.busy == nil)
    }

    /// With no runtime there is nothing that deletes the guest's files: an erase would show the guest gone until the
    /// next launch brought it back.
    @Test func aCopyWithNoSystemErasesNothing() {
        let (model, _) = model()
        model.driver = nil
        model.carriesNoSystem = true
        model.erase()
        #expect(model.guest != nil, "the guest's files are still there, so is the guest")
    }

    @Test func aCopyWithASystemStillStartsAndCreates() async throws {
        let (model, driver) = model()
        #expect(!model.carriesNoSystem)
        model.start(.normal)
        #expect(driver.begun.count == 1)
        let (fresh, _) = self.model(guest: false)
        fresh.create(Guest.fresh(on: fresh.host))
        #expect(await holds { fresh.guest != nil }, "Set Up creates the guest where a system is carried")
    }

    private func holds(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition() && ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(20)) }
        return condition()
    }

    // MARK: The screens

    private func home(_ model: AppModel, in lease: HostWindow.Lease) -> UIViewController {
        let controller = AndariumHostingController(
            rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
        lease.window.rootViewController = controller
        return controller
    }

    /// Waits up to ten seconds for what `look` finds.
    private func eventually<Found>(_ look: () -> Found?) async -> Found? {
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline {
            if let found = look() { return found }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return look()
    }

    /// A card whose text carries `words`, anywhere under `node`; the cards keep a figure and its unit on one
    /// line with no-break spaces, which count as spaces here.
    private func element(containing words: String, in node: NSObject) -> NSObject? {
        ScreenTree.nodes(in: node).first {
            $0.accessibilityLabel?.replacingOccurrences(of: "\u{A0}", with: " ").contains(words) == true
        }
    }

    @Test func startIsOffOnACopyWithNoSystemAndOnOtherwise() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (without, _) = model()
        without.carriesNoSystem = true
        let controller = home(without, in: lease)
        let start = try #require(
            await eventually { ScreenTree.button(labelled: "Start", in: controller.view) },
            "Home is up: is application accessibility on in this Simulator?")
        #expect(start.accessibilityTraits.contains(.notEnabled), "Start is off where nothing can run")
        let (with, _) = model()
        let second = home(with, in: lease)
        let enabled = try #require(await eventually { ScreenTree.button(labelled: "Start", in: second.view) })
        #expect(!enabled.accessibilityTraits.contains(.notEnabled))
    }

    @Test func setUpIsOffOnACopyWithNoSystemAndOnOtherwise() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (without, _) = model(guest: false)
        without.carriesNoSystem = true
        let controller = home(without, in: lease)
        let setUp = try #require(
            await eventually { ScreenTree.button(labelled: "Set up virtual machine", in: controller.view) },
            "Welcome is up: is application accessibility on in this Simulator?")
        #expect(setUp.accessibilityTraits.contains(.notEnabled))
        let (with, _) = model(guest: false)
        let second = home(with, in: lease)
        let enabled = try #require(
            await eventually { ScreenTree.button(labelled: "Set up virtual machine", in: second.view) })
        #expect(!enabled.accessibilityTraits.contains(.notEnabled))
    }

    /// At 2 GiB free a guest that has written its data starts, and Home says nothing of space; the first start
    /// of a guest says 3 GiB, the figure its refusal would.
    @Test func homesLowSpaceCardNamesTheFigureTheNextStartAsks() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (normal, _) = model(plan: .normal, freeBytes: 2 * Self.gib)
        let ordinary = home(normal, in: lease)
        _ = try #require(
            await eventually { ScreenTree.button(labelled: "Start", in: ordinary.view) },
            "Home is up: is application accessibility on in this Simulator?")
        try await Task.sleep(for: .milliseconds(500))
        #expect(element(containing: "Starting needs", in: ordinary.view) == nil, "a start of 1.5 GiB has room at 2 GiB")
        let (short, _) = model(plan: .normal, freeBytes: Limits.startReserveBytes - 1)
        let shortHome = home(short, in: lease)
        let shortCard = await eventually {
            element(containing: "Starting needs \(Formats.size(bytes: Limits.startReserveBytes)) free", in: shortHome.view)
        }
        #expect(shortCard != nil, "the card is there where a start would be refused, so its absence above is the room")
        let (first, _) = model(plan: .firstStart, freeBytes: 2 * Self.gib)
        let firstHome = home(first, in: lease)
        let card = await eventually { element(containing: "Starting needs 3 GiB free", in: firstHome.view) }
        #expect(card != nil, "the first start's card names the first start's reserve")
    }
}
