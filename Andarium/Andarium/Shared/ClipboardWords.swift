// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The words the clipboard feature shows. They live here, in one place, so
/// that the owner's wording lands in one file: the Home row's two lines, the
/// two notices over the session (`ClipboardNotice.swift`) and the card that
/// offers a copy (`ClipboardOffer.swift`).
enum ClipboardWords {
    static let title = String(localized: "Clipboard")
    /// Under the title while iOS refuses the reads.
    static let refused = CapabilityWords.microphoneDenied
    static let rowNote = String(
        localized: "Share copied text between Android and this device.",
        comment: "Note under the Capabilities section on Home, about the Clipboard switch.")
    static let refusedHint = String(
        localized:
            "Andarium isn\u{2019}t allowed to read copied text. Turning this on asks to open Settings.",
        comment: "VoiceOver hint of the Clipboard row while iOS refuses the reads.")
    /// The title of what sends the person to iOS's Settings; the guided setup's sheet, which no screen shows yet, is
    /// to carry it.
    static let accessTitle = String(
        localized: "Allow pasting from other apps",
        comment: "Title that sends the person to iOS\u{2019}s Settings for the Clipboard switch.")
    static let accessMessage = String(
        localized: "In Settings, tap Paste from Other Apps, then Allow.",
        comment:
            "Says which iOS setting allows the reads, in the notice over Android. Paste from Other Apps and Allow are the names iOS shows."
    )
    static let stoppedTitle = String(
        localized: "Copied text can\u{2019}t be sent to Android",
        comment:
            "Title of the notice over Android when this device\u{2019}s copies no longer go to Android by themselves.")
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
