// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The notice over the top of the session when Android asks for the location
/// and the host will not answer it, in the shape of the network notice: the way
/// out as its first button (Turn On for a switch that is off, Open Settings
/// where iOS holds the way out) and Not now. It takes touches only where it is
/// drawn, and it comes once in a run (`LocationNoticeState`).
struct LocationNoticeBanner: View {
    let cause: LocationNoticeCause
    let fix: () -> Void
    let notNow: () -> Void

    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: "location.slash.fill")
                .font(.title3)
                .foregroundStyle(Color.orange)
                .frame(width: 28)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 8) {
                VStack(alignment: .leading, spacing: 2) {
                    Text(LocationNoticeWords.title(cause))
                        .noticeTitleText()
                        .fixedSize(horizontal: false, vertical: true)
                    Text(LocationNoticeWords.detail(cause).keepingTogether)
                        .noticeBodyText()
                        .fixedSize(horizontal: false, vertical: true)
                }
                HStack(spacing: 8) {
                    Button(cause == .off ? LocationNoticeWords.turnOn : LocationNoticeWords.openSettings, action: fix)
                        .noticePrimaryButton(first: true)
                        .accessibilityHint(cause == .off ? LocationNoticeWords.turnOnHint : LocationNoticeWords.openSettingsHint)
                        .accessibilityIdentifier(cause == .off ? "location-notice-turn-on" : "location-notice-settings")
                    Button(action: notNow) { Text(LocationNoticeWords.notNow).noticeButtonWords() }
                        .buttonStyle(.bordered)
                        .accessibilityIdentifier("location-notice-not-now")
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
        .accessibilityIdentifier("location-notice")
        .turnedSlot(.location)
    }
}

/// The short confirmation after the notice's Turn On: Location is on, and
/// what to do if the app in the virtual machine is still searching. It has no
/// button and goes by itself (`LocationNoticeState.confirmationFor`).
struct LocationOnBanner: View {
    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: "location.fill")
                .font(.title3)
                .foregroundStyle(Color.accentColor)
                .frame(width: 28)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 2) {
                Text(LocationNoticeWords.onTitle)
                    .noticeTitleText()
                Text(LocationNoticeWords.onDetail.keepingTogether)
                    .noticeBodyText()
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .padding(.vertical, 10)
        .padding(.horizontal, 14)
        .frame(maxWidth: 480, alignment: .leading)
        .noticeBacking()
        .padding(.horizontal, 24)
        .accessibilityElement(children: .combine)
        .accessibilityIdentifier("location-notice-on")
        .turnedSlot(.locationOn)
    }
}
