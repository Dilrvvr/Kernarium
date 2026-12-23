// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

extension String {
    /// The text with four kinds of place marked where a line must not break.
    ///
    /// A figure keeps its unit: the space between a number and a byte or
    /// vCPU unit becomes a no-break space, so `1.5` never ends one line with
    /// `GiB` starting the next. A quoted name in Chinese or Japanese keeps
    /// its characters together: a word joiner sits between them, because
    /// those scripts break between any two characters and a name would
    /// otherwise be cut in the middle (`quotedNameLimit` is the longest one
    /// the rule joins). The characters on the screen are the same; only the
    /// line breaking changes. An arrow between two quoted names
    /// (“Settings”>“Apps”) stays with the name before it, so no line starts
    /// with it. The Chinese word for a tap is kept whole. Apply it where text is shown, never to a string a test, a log
    /// or a report reads.
    public var keepingTogether: String {
        var text = self
        text = Self.unitSpace.stringByReplacingMatches(
            in: text, range: NSRange(text.startIndex..., in: text), withTemplate: "$1\u{00A0}")
        text = Self.pathArrow.stringByReplacingMatches(
            in: text, range: NSRange(text.startIndex..., in: text), withTemplate: "$1\u{2060}$2")
        for pattern in Self.quotedNames {
            let matches = pattern.matches(in: text, range: NSRange(text.startIndex..., in: text))
            for match in matches.reversed() {
                guard let range = Range(match.range(at: 1), in: text) else { continue }
                let joined = text[range].map(String.init).joined(separator: "\u{2060}")
                text.replaceSubrange(range, with: joined)
            }
        }
        for word in Self.wholeWords {
            text = text.replacingOccurrences(of: word, with: word.map(String.init).joined(separator: "\u{2060}"))
        }
        return text
    }

    /// The words for a tap in Simplified and Traditional Chinese.
    private static let wholeWords = ["轻点", "點一下"]

    /// A digit, a space and a unit that is a word of its own.
    private static let unitSpace = try! NSRegularExpression(
        pattern: "([0-9]) (?=(?:[KMGT]i?B|vCPUs?)(?![A-Za-z]))")

    /// An arrow between two quoted names, right after the closing quote of
    /// the first: the greater-than sign of Chinese and the wide one of Japanese.
    private static let pathArrow = try! NSRegularExpression(
        pattern: "([\u{201D}\u{300D}])([>\u{FF1E}])")

    /// The most characters a quoted name has that the rule keeps on one
    /// line. It is the longest name the String Catalogs carry
    /// (`LineBreaksTests` reads them), so a longer name added later fails
    /// that test instead of being cut across two lines.
    static let quotedNameLimit = 14

    /// Two to `quotedNameLimit` Han, Hiragana or Katakana characters between
    /// the quotes of the language: the curly pair of Simplified Chinese and
    /// Japanese, the corner brackets of Traditional Chinese. A name with Latin
    /// letters in it is left alone.
    private static let quotedNames: [NSRegularExpression] = [
        try! NSRegularExpression(
            pattern: "\u{201C}([\\p{Han}\\p{Hiragana}\\p{Katakana}\u{30FC}]{2,\(quotedNameLimit)})\u{201D}"),
        try! NSRegularExpression(
            pattern: "\u{300C}([\\p{Han}\\p{Hiragana}\\p{Katakana}\u{30FC}]{2,\(quotedNameLimit)})\u{300D}"),
    ]
}
