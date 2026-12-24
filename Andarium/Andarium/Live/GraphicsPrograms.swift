// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The graphics programs Android draws with are prepared at every launch, from
/// the recording the application carries beside its system, so that a cold
/// start compiles fewer of them while Android draws its first screens. The
/// runtime replays the recording on a thread of its own while the application
/// is in front; nothing waits for it, and an application with no recording,
/// or one of another release, starts as it did without.
///
/// A harness launch states `ANDARIUM_GRAPHICS_PROGRAMS=0` to start without
/// them, which is how a device run compares the two, since the runner passes
/// only `KERNARIUM_` and `ANDARIUM_` names. A hosted test starts without them.
nonisolated enum GraphicsPrograms {
    static let environmentName = "ANDARIUM_GRAPHICS_PROGRAMS"

    static func prepares(in environment: [String: String]) -> Bool {
        environment[environmentName] != "0" && environment["XCTestConfigurationFilePath"] == nil
    }

    /// Call it after the shader caches are set up: the replay fills them. It
    /// loads the runtime and reads the recording off the calling thread.
    static func prepareAtLaunch(
        systemFolder: URL? = Bundle.main.resourceURL?.appendingPathComponent(SystemFolder.name),
        environment: [String: String] = ProcessInfo.processInfo.environment
    ) {
        guard prepares(in: environment), let systemFolder else { return }
        Task.detached(priority: .utility) {
            guard let recorded = GraphicsProgramsRecording(systemFolder: systemFolder),
                kernarium_runtime_loader_select(UInt32(KERNARIUM_RUNTIME_GUEST_ANDROID)) == 0
            else { return }
            _ = kernarium_runtime_loader_prepare_graphics_programs(recorded.url.path, recorded.releaseID)
        }
    }
}
