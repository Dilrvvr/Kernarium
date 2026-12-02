// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
import UIKit
@testable import Andarium

/// A guest that was kept in the Picture in Picture window, and ran short of
/// space: the pause lets go of the window, and when the suspension does not
/// hold and the person frees space and chooses Check Again, the guest is as
/// after an ordinary resume. The next leave finds the window the mode needs.
@MainActor @Suite(.serialized)
struct SpaceRecoveryWindowTests {
    private nonisolated final class Space: @unchecked Sendable {
        private let lock = NSLock()
        private var bytes: UInt64
        init(_ bytes: UInt64) { self.bytes = bytes }
        var value: UInt64 {
            get { lock.withLock { bytes } }
            set { lock.withLock { bytes = newValue } }
        }
    }

    /// Holds the runtime's run until the test lets it end.
    private nonisolated final class RunGate: @unchecked Sendable {
        private let semaphore = DispatchSemaphore(value: 0)
        func hold() { semaphore.wait() }
        func release() { semaphore.signal() }
    }

    private func until(_ seconds: Double = 10, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while !condition() && ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(20)) }
        return condition()
    }

    @Test func aGuestThatCouldNotPauseHasItsWindowAgainWhenTheSpaceIsThere() async throws {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: systemDirectory)
        var host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 41_000_000_000)
        host.supportsPictureInPicture = true
        var guest = Guest.fresh(on: host)
        guest.background = .pictureInPicture
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        let space = Space(41_000_000_000)
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")),
            freeSpace: { space.value })
        model.driver = runtime
        let gate = RunGate()
        runtime.prepareFilesOverride = { _ in }
        runtime.guestRunOverride = {
            gate.hold()
            return 0
        }
        defer { gate.release() }
        let window = runtime.background.window
        // The window is armed only where the system can show one, and the
        // Simulator's iPhone cannot: the test says it can.
        window.supported = { true }
        model.start(.normal)
        let view = GuestMetalView(frame: .zero, device: nil)
        runtime.viewDidLayout(view, GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
        try #require(await until { runtime.runActive && window.currentController != nil }, "the window was never armed")

        // The device runs short and the suspension does not hold (no guest
        // answers the pauser here): the window is let go of.
        space.value = 100 * Limits.bytesPerMiB
        let paused = await runtime.checkSpaceAfterPauseFailed()
        #expect(!paused)
        #expect(window.currentController == nil, "a guest paused for space keeps a window")

        // The person frees space and chooses Check Again.
        space.value = 41_000_000_000
        let recovered = await runtime.checkSpaceAfterPauseFailed()
        #expect(recovered)
        #expect(window.currentController != nil, "the recovered guest has no window for the next leave")
    }
}
