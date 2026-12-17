// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The words that Android was not told the screen's edges, over the top of the
/// session (`AppModel.edgesNoticeKind`): under "Whole screen" the guest kept to
/// the safe area, under "Extend to bottom" it keeps its area and may be partly
/// covered. It takes touches only where it is drawn, so the guest keeps the
/// rest of the screen, and it goes when the person dismisses it.
struct EdgesNoticeBanner: View {
    var kind: EdgesNotice.Kind = .keptToSafeArea
    let dismiss: () -> Void

    var body: some View {
        HStack(alignment: .center, spacing: 12) {
            Image(systemName: "exclamationmark.triangle.fill")
                .font(.title3)
                .foregroundStyle(Color.orange)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 2) {
                Text(kind.title)
                    .noticeTitleText()
                Text(kind.detail.keepingTogether)
                    .noticeBodyText()
                    .fixedSize(horizontal: false, vertical: true)
            }
            Button(action: dismiss) { Text(GraphicsNotice.dismissLabel).noticeButtonWords() }
                .buttonStyle(.bordered)
                .controlSize(.small)
                .accessibilityIdentifier("edges-notice-dismiss")
        }
        .padding(.vertical, 10)
        .padding(.horizontal, 14)
        .frame(maxWidth: 480)
        .noticeBacking()
        .padding(.horizontal, 24)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("edges-notice")
        .turnedSlot(.edges)
        // It appears over the guest unasked; VoiceOver says so without
        // moving from where the person is.
        .onAppear { VoiceOver.announce("\(kind.title). \(kind.detail)") }
    }
}
