// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// A line the code builds from pieces of two scripts: Arabic words, a
/// file's name, a figure with its Latin unit ("40 B", "480 dpi"). A line in a
/// language that reads right to left takes its direction from its first
/// strong character and places a number that follows Arabic letters and
/// precedes a Latin unit after the unit ("B 40"), so each piece is isolated
/// and the line starts with a right-to-left mark, as the String Catalogs'
/// Arabic texts do. In every other language the line is exactly the pieces
/// joined: nothing is added.
public enum MixedDirectionText {
    /// The language Andarium's text is shown in.
    public static var appLanguage: String { Bundle.main.preferredLocalizations.first ?? "en" }

    /// Whether `language` reads right to left.
    public static func readsRightToLeft(_ language: String) -> Bool {
        Locale.Language(identifier: language).characterDirection == .rightToLeft
    }

    /// `parts` joined by `separator`, each part isolated and the line made
    /// right to left where `language` reads right to left.
    public static func line(
        _ parts: [String], separator: String = " \u{00B7} ", language: String = appLanguage
    ) -> String {
        guard !parts.isEmpty, readsRightToLeft(language) else { return parts.joined(separator: separator) }
        return "\u{200F}" + parts.map { "\u{2068}\($0)\u{2069}" }.joined(separator: separator)
    }
}
