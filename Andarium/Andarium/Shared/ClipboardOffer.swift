// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import SwiftUI

/// The card over the session that offers to send a copy made on this device to Android: it holds the system's Paste
/// control, whose tap reads the pasteboard with no prompt. The run's clipboard says when there is something to
/// offer (`ClipboardSync.checkOffer`), from the pasteboard's change count and whether it holds text, never its
/// text. The card goes by itself after `lingerFor` (never while VoiceOver or Switch Control runs), with its close
/// button, on a tap, on the next copy (which brings a card of its own), with the run or the application leaving the
/// front, and when iOS reports no size for its control.
struct ClipboardOffer: Equatable, Identifiable {
    /// The offer's number. Each offer draws a fresh control: iOS refuses a control that was made before the
    /// application came to the front, and the control of an offer that was replaced must not live on.
    let id: Int
    /// When VoiceOver was told of this offer, or of the one this replaced unsaid.
    let saidAt: ContinuousClock.Instant

    /// How long an offer stays when nothing touches it.
    static let lingerFor = Duration.seconds(8)

    /// A card that replaces one VoiceOver was told of this recently, while nothing has touched it, is the same news:
    /// a copy replaced just after it was read comes to the next look at the pasteboard.
    static let sayAgainAfter = Duration.milliseconds(1_500)
}

extension AppModel {
    /// A copy on this device is there to be sent: a card with a fresh control, told once, with its time.
    func offerClipboardPaste() {
        // Open side keys and their shade can lie over the card, and iOS asks permission for a tap on a covered control.
        session.closeSideKeys()
        clipboardOfferNumber += 1
        let now = ContinuousClock.now
        let saidJustNow = clipboardOffer.flatMap { now - $0.saidAt < ClipboardOffer.sayAgainAfter ? $0.saidAt : nil }
        clipboardOffer = ClipboardOffer(id: clipboardOfferNumber, saidAt: saidJustNow ?? now)
        if saidJustNow == nil { announce(ClipboardWords.offerAnnouncement) }
        clipboardOfferExpiry?.cancel()
        clipboardOfferExpiry = nil
        // A person on VoiceOver or Switch Control is not hurried: the card stays until a tap, a close or the next
        // copy.
        guard !voiceOverRunning(), !switchControlRunning() else { return }
        clipboardOfferExpiry = Task { [weak self] in
            await self?.clipboardNoticeSleep(ClipboardOffer.lingerFor)
            guard !Task.isCancelled else { return }
            self?.endClipboardOffer()
        }
    }

    /// The offer is over, however it ended: nothing shows.
    func endClipboardOffer() {
        clipboardOfferExpiry?.cancel()
        clipboardOfferExpiry = nil
        guard clipboardOffer != nil else { return }
        clipboardOffer = nil
    }
}

/// The card: one row like the notice banners, with an icon, the caption, the system's Paste control and a close
/// button. It must stay opaque and still: iOS refuses a Paste control that is faded, covered, scaled down or moving
/// (the tap then asks the person for permission), so nothing here, and nothing in the notices around it, sets an
/// opacity, a blur or a scale on the card or animates it.
struct ClipboardOfferBanner: View {
    let paste: any ClipboardPasting
    let close: () -> Void

    var body: some View {
        HStack(alignment: .center, spacing: 12) {
            Image(systemName: "doc.on.doc")
                .font(.title3)
                .foregroundStyle(Color.accentColor)
                .accessibilityHidden(true)
            Text(ClipboardWords.offerCaption)
                .noticeTitleText()
                .fixedSize(horizontal: false, vertical: true)
            ClipboardPasteControl(paste: paste, hint: ClipboardWords.offerHint, unavailable: close)
                .fixedSize()
                .accessibilityIdentifier("clipboard-offer-paste")
                .turnedReadingOrder(TurnedReadingRank.primary)
            Button(action: close) {
                Image(systemName: "xmark")
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(.secondary)
                    // A 44-point target, drawn as the 28-point mark.
                    .frame(width: 44, height: 44)
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .padding(-8)
            .accessibilityLabel(AndroidAppsWords.dismiss)
            .accessibilityIdentifier("clipboard-offer-close")
            .turnedReadingOrder(TurnedReadingRank.close)
        }
        .padding(.vertical, 10)
        .padding(.horizontal, 14)
        .noticeBacking()
        .frame(maxWidth: 480)
        .padding(.horizontal, 24)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("clipboard-offer")
        .turnedSlot(.paste)
    }
}
