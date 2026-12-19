// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_BACKGROUND_MODES

import AndariumCore
import SwiftUI

/// Home's Background section: what Android does when the person leaves
/// Andarium, as one row with a menu of the choices that work on this system
/// (`BackgroundModeOffer`) and a note under it for the choice in force. The
/// section is drawn only where there is a choice: on a device and an image that
/// offer nothing but Pause, Android pauses and the section is not there. The row
/// is the session's Settings' as well (`BackgroundRows`), where the choice can
/// change while Android runs: a choice applies at the next leave.
struct BackgroundSection: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if let guest = model.guest, model.backgroundOffer.isChoice {
            let inForce = model.backgroundOffer.effective(guest.background)
            HomeSection(heading: BackgroundWords.sectionTitle) {
                BackgroundModeRow(inForce: inForce)
            } footer: {
                SectionNote(BackgroundWords.note(inForce))
            }
            .id("background")
        }
    }
}

#endif
