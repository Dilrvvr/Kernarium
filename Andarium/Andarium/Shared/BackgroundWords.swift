// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_BACKGROUND_MODES

import AndariumCore
import SwiftUI

/// Every word of Home's Background section, which the session's Settings shows
/// as well, in one place. The words are the owner's to choose; these are the
/// proposals. They are in a table of their own (`Background.xcstrings`), which
/// a build without background modes (`NO_BACKGROUND_MODES`) leaves out with the
/// section.
enum BackgroundWords {
    static var sectionTitle: Text {
        Text(
            "Background", tableName: "Background",
            comment: "Home section: what Android does when the person leaves Andarium.")
    }
    static let rowTitle = String(
        localized: "When you leave", table: "Background",
        comment: "The row of Home's Background section whose menu says what Android does when the person leaves Andarium. Its current choice is the line under it.")

    /// The name of a choice, in the row and in its menu. A mode that is not
    /// offered is in force as Pause (`BackgroundModeOffer.effective`).
    static func title(_ mode: BackgroundMode) -> String {
        switch mode {
        case .pause:
            return String(
                localized: "Pause Android", table: "Background",
                comment: "A choice of Home's \"When you leave\": Android pauses while Andarium is out of the foreground.")
        case .media:
            return String(
                localized: "Keep media playing", table: "Background",
                comment: "A choice of Home's \"When you leave\": Android keeps running while one of its apps plays music, a podcast or other media.")
        case .pictureInPicture:
            return String(
                localized: "Picture in Picture", table: "Background",
                comment: "A choice of Home's \"When you leave\": Android keeps running in a small window over the person's other apps. iOS's own name for the feature.")
        }
    }

    /// The line under a choice in the menu.
    static func subtitle(_ mode: BackgroundMode) -> String {
        switch mode {
        case .pause:
            return String(localized: "Everything pauses", table: "Background", comment: "The line under \"Pause Android\" in the \"When you leave\" menu.")
        case .media:
            return String(localized: "Music and podcasts go on", table: "Background", comment: "The line under \"Keep media playing\" in the \"When you leave\" menu.")
        case .pictureInPicture:
            return String(
                localized: "Android stays in a small window", table: "Background",
                comment: "The line under \"Picture in Picture\" in the \"When you leave\" menu.")
        }
    }

    /// What the choice in force does, under the section.
    static func note(_ mode: BackgroundMode) -> String {
        switch mode {
        case .pause:
            return String(
                localized: "Android pauses while you are away.", table: "Background",
                comment: "The note under Home's Background section while Pause Android is chosen.")
        case .media:
            return String(
                localized: "Music and podcasts keep playing after you leave. Other apps pause.", table: "Background",
                comment: "The note under Home's Background section while Keep media playing is chosen.")
        case .pictureInPicture:
            return String(
                localized: "Android keeps running in a small window. Close it to pause Android.", table: "Background",
                comment: "The note under Home's Background section while Picture in Picture is chosen.")
        }
    }

    static func symbol(_ mode: BackgroundMode) -> String {
        switch mode {
        case .pause: "pause.fill"
        case .media: "music.note"
        case .pictureInPicture: "pip.fill"
        }
    }
}

#endif
