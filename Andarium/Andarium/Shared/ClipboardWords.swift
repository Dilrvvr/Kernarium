// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The words the clipboard feature shows. They live here, in one place, so
/// that the owner's wording lands in one file: the Home row's lines, the
/// guided setup's sheet and its page (`ClipboardSetupSheet.swift`), the
/// notices over the session (`ClipboardNotice.swift`) and the card that offers
/// a copy (`ClipboardOffer.swift`).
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
    /// The title of the guided setup's sheet, and of the notice over Android after iOS asked.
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

    static func settingsNoticeTitle(_ kind: ClipboardSettingsNotice) -> String {
        switch kind {
        case .asked: accessTitle
        case .stopped: stoppedTitle
        }
    }

    // MARK: The guided setup

    /// Under the title while iOS may still ask.
    static let setupAsksEachTime = String(
        localized: "Otherwise, you\u{2019}ll be asked each time.",
        comment: "Under the title of the sheet that sets up pasting from other apps: why it is worth doing.")
    /// Under the title where iOS refuses the reads.
    static let setupDenied = String(
        localized: "Otherwise, copied text can\u{2019}t reach Android.",
        comment: "Under the title of the same sheet where iOS doesn\u{2019}t let Andarium read copied text.")
    static let setupPasteStep = String(
        localized: "When asked, tap Allow Paste.",
        comment:
            "First step on the setup sheet, and a note on its last screen. Allow Paste is the name of the button in iOS\u{2019}s question."
    )
    static let setupContinue = String(
        localized: "Continue", comment: "Button of the setup sheet, after which iOS asks about pasting.")
    static let setupOnTitle = String(
        localized: "Clipboard is on", comment: "Title of the setup sheet\u{2019}s last screen.")
    static let setupWorks = String(
        localized: "Copy and paste text between Android and this device.",
        comment: "What works now, on the setup sheet\u{2019}s last screen.")
    static let setupStillAsks = String(
        localized: "If Paste from Other Apps isn\u{2019}t set to Allow, open Settings.",
        comment:
            "Note on the setup sheet after a visit to Settings. Paste from Other Apps and Allow are the names iOS shows. It ends with the button below."
    )
    /// Under the title of Home's row while iOS asks.
    static let asksEachTime = String(
        localized: "Asks to paste each time",
        comment:
            "Line under the Clipboard switch on Home while iOS asks before each paste. Tapping it shows how to allow it. No full stop."
    )

    // MARK: The Copy page

    static let copyPageLine = String(
        localized: "Tap Copy, then tap Allow Paste when asked.",
        comment:
            "The one line of a page with a Copy button, shown when nothing has been copied yet. Allow Paste is the name of the button in iOS\u{2019}s question."
    )
    static let copyPageButton = String(
        localized: "Copy", comment: "The button of that page: it copies the word Andarium.")
}
