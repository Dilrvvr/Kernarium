// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The preview's states of Android not starting that need no runtime: a copy
/// with no system, a chip with no Metal 4, a first start with no room, and the
/// ends a start itself makes before the runtime runs the guest, or a guest
/// the restart guard stopped. `FailedStartUITests` and
/// `StartPreconditionsUITests` hold their words.
@MainActor
enum FailedStartPreview {
    /// The screens whose Home has the guest the preview made; the others open at Welcome (`welcomeScreens`).
    static let welcomeScreens: Set<String> = ["welcome-no-system", "welcome-no-metal"]

    /// The screens that state a device with little free space (`PreviewData.host(lowSpace:)`).
    static let lowSpaceScreens: Set<String> = ["home-first-start-low-space"]

    static func apply(screen: String, to model: AppModel) {
        switch screen {
        case "home-no-system", "welcome-no-system":
            // What a launch of a copy with no usable system leaves: no runtime, and the alert that says why.
            model.carriesNoSystem = true
            model.alert = AppAlert(
                title: String(localized: "Andarium is incomplete"),
                message: String(localized: "This copy of Andarium does not carry a system."))
        case "home-no-metal", "welcome-no-metal":
            model.host.runsGuestGraphics = false
        case "home-first-start-low-space":
            model.plan = .firstStart
        case "failed-before-runtime":
            // A start that ended before the runtime ran the guest: here, the display was not ready.
            model.fail(
                RunEnd(result: -1, startFailure: "the display is not ready", beforeRuntime: true),
                uptimeSeconds: nil)
        case "failed-loop":
            // The guest the loop guard stopped for restarting too early: the runtime's restart-loop result (-100).
            model.fail(RunEnd(result: -100, restartedInALoop: true), uptimeSeconds: 12)
        default:
            break
        }
    }
}
