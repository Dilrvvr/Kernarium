// SPDX-License-Identifier: GPL-2.0-or-later

import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The line under a row's title is shown whole. A translation, or a narrow
/// window, can give it three lines or more, and the row grows to hold them
/// instead of ending the note in an ellipsis.
@MainActor
@Suite struct OptionRowNoteTests {
    /// The height of a row `width` points wide whose note says `note`, in the
    /// language's locale.
    private func height(of note: String, width: CGFloat, language: String = "en") -> CGFloat {
        let row = OptionRow(title: "Bluetooth LE", detail: note, asset: BluetoothRow.iconAsset) {
            Toggle("Bluetooth LE", isOn: .constant(false)).labelsHidden()
        }
        let controller = UIHostingController(
            rootView: row.frame(width: width).environment(\.locale, Locale(identifier: language)))
        return controller.sizeThatFits(in: CGSize(width: width, height: .greatestFiniteMagnitude)).height
    }

    /// A note of `count` lines, whatever the width, of the script of the
    /// language: Japanese and Chinese lines are taller than Latin ones, and
    /// Arabic letters are as narrow as Latin ones.
    private func lines(_ count: Int, _ language: String = "en") -> String {
        let glyph =
            language == "en" || language == "es"
            ? "a" : language == "ar" ? "\u{0628}" : language == "ja" ? "\u{3042}" : "\u{5B57}"
        return (0..<count).map { _ in glyph }.joined(separator: "\n")
    }

    @Test func aNoteOfManyLinesGivesTheRowEveryLine() {
        let two = height(of: lines(2), width: 320)
        // A line takes more than ten points; with the limit of two lines it takes none.
        let line = height(of: lines(3), width: 320) - two
        #expect(line > 10, "a third line adds \(line) points")
        #expect(abs(height(of: lines(5), width: 320) - two - 3 * line) < 1)
        #expect(abs(height(of: lines(9), width: 320) - two - 7 * line) < 1)
    }

    /// The approved note under Bluetooth, in each language, at the width of
    /// an iPhone 375 points wide (its row is 343 wide), of a narrow iPad
    /// window, and of a width at which Chinese needs more than two lines too:
    /// the row is taller than a row of two lines, so nothing of the note is cut.
    /// Arabic's note is about as long as English's and may fit two lines at an
    /// iPhone's width, so it is measured at the two narrower widths.
    @Test(arguments: [
        ("en", 343.0), ("ja", 343.0), ("es", 343.0), ("en", 280.0), ("ja", 280.0), ("es", 280.0), ("ar", 280.0),
        ("zh-Hans", 240.0), ("zh-Hant", 240.0), ("ar", 240.0),
    ])
    func theBluetoothNoteIsNotCut(language: String, width: Double) {
        let note = String(localized: LocalizedStringResource(
            "Only Bluetooth Low Energy devices that don\u{2019}t need pairing.",
            locale: Locale(identifier: language), bundle: .main))
        let two = height(of: lines(2, language), width: width, language: language)
        #expect(height(of: note, width: width, language: language) > two, "\(language) at \(width)")
    }
}
