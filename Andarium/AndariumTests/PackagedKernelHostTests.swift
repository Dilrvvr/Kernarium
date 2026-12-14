// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The kernel the screens and the run report name is the one this build's
/// runtime carries, not the one the system image was qualified with. The Info
/// sheet is read through accessibility, which SwiftUI publishes only while
/// application accessibility is on (`ApplicationAccessibilityEnabled`).
@MainActor
@Suite(.serialized)
struct PackagedKernelHostTests {
    /// Runs `body` on the entry of a launch with an isolated guest of its own,
    /// whose hub's cache the rows that replace the hub take turns over.
    private func withEntry(_ body: (AppEntry) async throws -> Void) async throws {
        await AndroidAppsHubLock.shared.acquire()
        let name = "packaged-kernel"
        defer {
            try? FileManager.default.removeItem(at: AppEntry.guestDirectory(instance: name))
            Task { await AndroidAppsHubLock.shared.release() }
        }
        var isolated = LaunchOverrides()
        isolated.instance = name
        try await body(AppEntry(overrides: isolated))
    }

    /// What the staged system image's manifest says of its kernel.
    private func imageKernel() throws -> String {
        let folder = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let manifest = try Data(contentsOf: folder.appendingPathComponent(SystemFolder.manifest))
        return try SystemInfo(manifest: manifest, appVersion: "1").kernel
    }

    /// What Info says, once it is drawn down to the section after System info.
    private func info(_ model: AppModel) async throws -> [String] {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let view = InfoSheet(page: nil).environment(model).frame(width: 440, height: 1100)
        let controller = UIHostingController(rootView: view)
        lease.window.rootViewController = controller
        let deadline = ContinuousClock.now + .seconds(10)
        while true {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            let said = ScreenTree.nodes(in: controller.view).flatMap {
                [$0.accessibilityLabel, $0.accessibilityValue].compactMap { $0 }
            }
            if said.contains("Project on GitHub") { return said }
            try #require(
                ContinuousClock.now < deadline,
                "Info was not drawn; is ApplicationAccessibilityEnabled on? \(said)")
            try await Task.sleep(for: .milliseconds(50))
        }
    }

    @Test func thisBuildNamesTheKernelOfItsOwnRuntime() async throws {
        let release = try #require(
            PackagedKernel.release(inFrameworks: Bundle.main.privateFrameworksURL),
            "the embedded runtime framework records no release and its banner could not be read")
        let image = try imageKernel()
        try await withEntry { entry in
            let model = entry.makeModel(environment: [:])
            #expect(
                model.system.kernel == SystemInfo.kernelName(release: release),
                "the runtime carries \(release), the image's manifest says \(image)")
        }
    }

    @Test func infoTheBootStepsAndTheReportNameThePackagedKernelNotTheImages() async throws {
        let image = try imageKernel()
        #expect(image != "Linux 9.9.9")
        try await withEntry { entry in
            let model = entry.makeModel(environment: [:], packagedKernel: "9.9.9-gpackaged")
            #expect(model.system.kernel == "Linux 9.9.9")

            let said = try await info(model)
            #expect(said.contains { $0.contains("Linux 9.9.9") }, "\(said)")
            #expect(!said.contains { $0.contains(image) }, "\(said)")

            let guest = Guest.fresh(on: model.host)
            for kind in [BootKind.normal, .firstStart, .upgrade, .recovery, .restart] {
                let details = BootView.steps(kind, guest: guest, system: model.system).map(\.detail)
                #expect(details.contains { $0.contains("9.9.9") }, "\(kind): \(details)")
            }

            let report = model.runReport
            #expect(report.contains("Linux 9.9.9"), "\(report)")
            #expect(!report.contains(image), "\(report)")
        }
    }
}
