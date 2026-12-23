// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// Home's and Welcome's card for a capability this installation of Andarium was
/// signed without: Increased Memory Limit, or Extended Virtual Addressing where
/// the address space holds no virtual machine. It explains what the virtual
/// machine's memory row below it offers, in the words of this way of installing
/// it (`HostDevice.installation`), and its one button, How to fix, opens the
/// project's notes on sideloading where they apply. Start stays possible, so the card has no close button: it shows for as long as
/// something is missing, before every start. A session shows none, and
/// nothing is shown where nothing is missing or the installation cannot be
/// judged (the Simulator, a Mac). The words are `EntitlementNotice`.
struct EntitlementNoticeCard: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if let notice = model.entitlementNoticeShowing {
            let installation = model.host.installation
            NoticeCard(
                symbol: "memorychip", color: .orange,
                title: notice.title, text: notice.text(installation: installation),
                action: EntitlementNotice.offersHowToFix(installation: installation)
                    ? NoticeAction(
                        label: EntitlementNotice.buttonLabel, hint: EntitlementNotice.buttonHint,
                        identifier: "entitlement-notice-fix", perform: { model.openSideloadingGuide() })
                    : nil
            )
            .accessibilityElement(children: .contain)
            .accessibilityIdentifier("home-entitlement-notice")
        }
    }
}
