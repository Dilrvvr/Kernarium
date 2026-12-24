// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import GuestHostCore
import SwiftUI

/// The words that iOS keeps a connected controller's Guide button, over the top
/// of the session (`GamepadGuideButtonNotice`), with the way to the setting and
/// Dismiss. It takes touches only where it is drawn, so the guest keeps the rest
/// of the screen.
struct GuideButtonNoticeBanner: View {
    let openSettings: () -> Void
    let dismiss: () -> Void

    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: "gamecontroller.fill")
                .font(.title3)
                .foregroundStyle(Color.orange)
                .frame(width: 28)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 8) {
                VStack(alignment: .leading, spacing: 2) {
                    Text(GamepadGuideButtonWords.title)
                        .noticeTitleText()
                        .fixedSize(horizontal: false, vertical: true)
                    Text(GamepadGuideButtonWords.detail(guest: "Android").keepingTogether)
                        .noticeBodyText()
                        .fixedSize(horizontal: false, vertical: true)
                }
                HStack(spacing: 8) {
                    Button(LocationNoticeWords.openSettings, action: openSettings)
                        .noticePrimaryButton(first: true)
                        .accessibilityIdentifier("guide-button-notice-settings")
                    Button(action: dismiss) { Text(GraphicsNotice.dismissLabel).noticeButtonWords() }
                        .buttonStyle(.bordered)
                        .accessibilityIdentifier("guide-button-notice-dismiss")
                }
                .controlSize(.small)
            }
        }
        .padding(.vertical, 10)
        .padding(.horizontal, 14)
        .frame(maxWidth: 480, alignment: .leading)
        .noticeBacking()
        .padding(.horizontal, 24)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("guide-button-notice")
        .turnedSlot(.guideButton)
        .announcedNotice("\(GamepadGuideButtonWords.title). \(GamepadGuideButtonWords.detail(guest: "Android"))")
    }
}
