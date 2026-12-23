// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import MetalKit
import Testing
@testable import Andarium

/// The runtime's own run, in the process the tests are hosted in: a start that cannot prepare its disks returns the
/// status that says why, before any guest starts, and the failure screen reads that status.
@MainActor
@Suite(.serialized)
struct RuntimeStartResultTests {
    /// `kernarium_runtime_loader_run` over `release` and `dataDisk`, the second left out where nil, asked for
    /// root where `rootBoot`.
    private func run(release: URL, dataDisk: URL?, rootBoot: Bool = false) -> Int32 {
        var request = kernarium_runtime_boot()
        request.struct_size = UInt32(MemoryLayout<kernarium_runtime_boot>.size)
        request.width = 1280
        request.height = 720
        request.dots_per_inch = 240
        request.guest_memory_mib = 2048
        request.guest_processor_count = 2
        request.android_data_gib = 8
        request.android_root = rootBoot ? 1 : 0
        let view = MTKView(frame: CGRect(x: 0, y: 0, width: 64, height: 64), device: nil)
        return release.path.withCString { releasePath in
            request.android_release_path = releasePath
            guard let dataDisk else { return kernarium_runtime_loader_run(view, &request) }
            return dataDisk.path.withCString { dataPath in
                request.android_data_disk_path = dataPath
                return kernarium_runtime_loader_run(view, &request)
            }
        }
    }

    /// The runtime loaded in this process, and a folder of the test's own with an empty release folder in it.
    private func prepared() throws -> (directory: URL, release: URL) {
        try #require(kernarium_runtime_loader_select(1) == 0, "the hosted process loads the Android runtime")
        try #require(kernarium_runtime_loader_guest_memory_admitted(2048) != 0)
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("runtime-start-\(UUID().uuidString)", isDirectory: true)
        let release = directory.appendingPathComponent("release", isDirectory: true)
        try FileManager.default.createDirectory(at: release, withIntermediateDirectories: true)
        return (directory, release)
    }

    /// The end of a run that returned `status` before its kernel ran.
    private func ended(_ status: Int32) -> RunEnd {
        LiveRuntime.runEnd(result: status, memoryMiB: 2048, stoppedByUser: false, boot: .starting)
    }

    /// The failure screen's card for that end.
    private func card(_ status: Int32) -> EndCard {
        EndCard(
            ended(status), leastOfferedMiB: 1024, entitlements: AppEntry.memoryEntitlements(),
            installation: .standalone)
    }

    /// The system the application carries.
    private func carried() throws -> URL {
        try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
    }

    @Test func aDataDiskThatIsNoDiskIsReturnedAsUnusable() throws {
        let (directory, _) = try prepared()
        defer { try? FileManager.default.removeItem(at: directory) }
        let disk = directory.appendingPathComponent("data.img")
        try Data(repeating: 0x5a, count: 4096).write(to: disk)

        let status = run(release: try carried(), dataDisk: disk)

        #expect(status == Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE))
        #expect(card(status) == .unpreparedFiles)
    }

    @Test func rootAskedOfASystemWithoutItsImageIsReturnedAsSuch() throws {
        let (directory, release) = try prepared()
        defer { try? FileManager.default.removeItem(at: directory) }
        // A clone of the system's disks, without the root boot image beside them.
        try FileManager.default.copyItem(
            at: try carried().appendingPathComponent("guest"), to: release.appendingPathComponent("guest"))

        let status = run(release: release, dataDisk: directory.appendingPathComponent("data.img"), rootBoot: true)

        #expect(status == Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE))
        #expect(ended(status).cause == .rootImage)
    }

    @Test func aReleaseWithoutItsFilesIsReturnedAsADamagedSystem() throws {
        let (directory, release) = try prepared()
        defer { try? FileManager.default.removeItem(at: directory) }
        let disk = directory.appendingPathComponent("data.img")

        // A request with no data disk is refused as such, so the runtime has a kernel and the status below is
        // the preparation's.
        #expect(run(release: release, dataDisk: nil) == -1)
        let status = run(release: release, dataDisk: disk)
        #expect(status == Int32(KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED))
        #expect(card(status) == .damagedApp)
        #expect(!FileManager.default.fileExists(atPath: disk.path))
    }
}
