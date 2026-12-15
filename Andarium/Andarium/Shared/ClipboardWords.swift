// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The words the clipboard feature shows. They live here, in one place, so
/// that the owner's wording lands in one file: the Home row's two lines, the
/// two notices over the session (`ClipboardNotice.swift`) and the card that
/// offers a copy (`ClipboardOffer.swift`).
enum ClipboardWords {
    static let title = String(localized: "Clipboard")
    static let pasteFailed = String(
        localized: "Couldn\u{2019}t paste into Android.",
        comment: "Short notice over Android when a paste from this device could not be made. A one-line sentence.")
    static let pasteSent = String(
        localized: "Copied to Android.",
        comment:
            "Short notice over Android after the Paste button on the card sent this device\u{2019}s text to Android\u{2019}s clipboard. A one-line sentence."
    )
    static let offerCaption = String(
        localized: "Copied on this device",
        comment:
            "Caption on the card over Android that offers to send the text just copied on this device to Android. The system\u{2019}s own Paste button is beside it. A short phrase, no full stop."
    )
    static let offerAnnouncement = String(
        localized: "Text copied on this device. Paste is at the top of the screen.",
        comment:
            "What VoiceOver says when the card with the system Paste button comes up over Android after a copy on this device. Paste is the name of the system\u{2019}s button."
    )
    static let offerHint = String(
        localized: "Sends the text to Android\u{2019}s clipboard.",
        comment: "VoiceOver hint of the system Paste button on the card that offers a copy made on this device.")
}
