// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The preview's states of the Display sheet's "Wide color". The preview stands
/// in for a device, so every screen has what a phone has: a release that names
/// wide colour and a screen with a Display P3 gamut, and the switch on, as a
/// person who never opened the sheet has it. This version does not offer the
/// switch (`WideColour.isOffered`), so only the screens listed here draw it:
/// it on, and the others, one reason each: the switch off, a screen with
/// standard colours, a release made before it, and the Simulator itself.
@MainActor
enum WideColourPreview {
    /// The sheet's screens of the section, each of which opens the Display sheet.
    static let sheetScreens: Set<String> = [
        "display-sheet-wide-on", "display-sheet-wide-off", "display-sheet-wide-screen", "display-sheet-wide-screen-off",
        "display-sheet-wide-release", "display-sheet-wide-simulator",
    ]

    static func apply(screen: String, to model: AppModel) {
        model.versionOffersWideColour = WideColour.isOffered || sheetScreens.contains(screen)
        model.releaseOffersWideColour = screen != "display-sheet-wide-release"
        model.wideColourHostIsSimulator = screen == "display-sheet-wide-simulator"
        let standardScreen = screen == "display-sheet-wide-screen" || screen == "display-sheet-wide-screen-off"
        model.statedDisplayGamutIsP3 = !standardScreen
        model.screenDidChange(nativeScale: model.screenNativeScale, displayGamutIsP3: !standardScreen)
        switch screen {
        case "display-sheet-wide-off", "display-sheet-wide-screen-off":
            model.setWideColour(false)
        default:
            break
        }
    }
}
