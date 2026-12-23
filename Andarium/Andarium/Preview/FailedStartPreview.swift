// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The preview's states of Android not starting that need no runtime: a copy
/// with no system, settings that cannot be read, a chip with no Metal 4, a
/// start with no room, and the ends of a run that the failure screen words each
/// in its own way. `FailedStartUITests` and `StartPreconditionsUITests` hold
/// their words.
@MainActor
enum FailedStartPreview {
    /// The screens whose Home has the guest the preview made; the others open at Welcome (`welcomeScreens`).
    static let welcomeScreens: Set<String> = [
        "welcome-no-system", "welcome-no-metal", "welcome-unreadable-settings",
    ]

    /// The screens that state a device with little free space (`PreviewData.host(lowSpace:)`).
    static let lowSpaceScreens: Set<String> = [
        "home-first-start-low-space", "home-storage-refused", "home-storage-refused-none",
    ]

    static func apply(screen: String, to model: AppModel) {
        switch screen {
        case "home-no-system", "welcome-no-system":
            // What a launch of a copy with no usable system leaves: no runtime, and the alert that says why.
            model.carriesNoSystem = true
            model.alert = AppAlert(
                title: String(localized: "Andarium is incomplete"),
                message: String(
                    localized:
                        "This copy of Andarium is missing files it needs to start. Install Andarium again to fix it. Your virtual machine is erased if you delete Andarium first."
                ))
        case "home-no-metal", "welcome-no-metal":
            model.host.runsGuestGraphics = false
        case "home-first-start-low-space":
            model.plan = .firstStart
        case "welcome-unreadable-settings":
            model.incompleteStorage = IncompleteStorage(
                refusal: .unreadableSettings, guest: Guest.fresh(on: model.host))
        case "home-storage-refused", "home-storage-refused-none":
            // A Start the free space refuses. The snapshot list is read first, as Home has read it by the
            // time a person presses Start, so the alert offers to manage what there is.
            Task {
                await model.snapshots.reload()
                model.startBlockedNeededBytes = model.nextStartReserveBytes
                model.startBlocked = true
            }
        case "failed-before-runtime":
            // A start that ended before the runtime ran the guest, with no cause named.
            model.fail(
                RunEnd(result: -1, startFailure: "the display is not ready", beforeRuntime: true),
                uptimeSeconds: nil)
        case "failed-loop":
            // The guest the loop guard stopped for restarting too early: the runtime's restart-loop result (-100).
            model.fail(RunEnd(result: -100, restartedInALoop: true), uptimeSeconds: 12)
        case "failed-damaged-app":
            model.fail(
                RunEnd(
                    result: -1, startFailure: "the runtime could not be loaded", beforeRuntime: true,
                    cause: .damagedApp),
                uptimeSeconds: nil)
        // The reason beside the number is what the report of the app carries (`LiveRuntime.startFailure(result:)`).
        case "failed-files":
            model.fail(
                RunEnd(
                    result: -104, startFailure: "the data disk could not be prepared: runtime result -104",
                    cause: .unpreparedFiles),
                uptimeSeconds: nil)
        case "failed-no-space":
            model.fail(
                RunEnd(result: -103, startFailure: "no room for the data disk: runtime result -103", cause: .noSpace),
                uptimeSeconds: nil)
        case "failed-camera-memory":
            model.fail(
                RunEnd(
                    result: -106, startFailure: "the cameras leave no graphics memory: runtime result -106",
                    cause: .cameraMemory),
                uptimeSeconds: nil)
        case "failed-out-of-memory":
            model.fail(RunEnd(result: -2, cause: .outOfMemory), uptimeSeconds: 4)
        case "failed-setup":
            model.fail(RunEnd(result: -4, cause: .setupFailed), uptimeSeconds: 4)
        case "failed-unsupported-setup":
            model.fail(RunEnd(result: -3, cause: .unsupportedSetup), uptimeSeconds: 4)
        case "failed-screen-not-ready":
            model.fail(
                RunEnd(
                    result: -1, startFailure: "the display is not ready", beforeRuntime: true,
                    cause: .screenNotReady),
                uptimeSeconds: nil)
        case "failed-root-paused":
            model.fail(RunEnd(result: -100, restartedInALoop: true, rootPaused: true), uptimeSeconds: 12)
        case "failed-memory-minimum":
            // The device would not give the smallest size the ruler offers.
            model.fail(
                RunEnd(
                    result: -101,
                    memoryRefusedMiB: model.host.memory.minimumMiB(vCPUs: model.guest?.cores ?? 1)),
                uptimeSeconds: nil)
        default:
            break
        }
    }
}
