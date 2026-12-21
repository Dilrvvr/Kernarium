// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import Andarium

/// The Arabic text the application ships keeps its order when it is right to left: it carries no legacy bidi
/// embedding or override, and each argument of a sentence is isolated between U+2068 and U+2069, so that a Latin
/// name, a version or an address keeps its own order inside the line. The lookup reads the tables of the build's
/// `ar.lproj`, so a string the catalogs gain is checked without a list here. `tests/tooling/andarium` checks the
/// catalogs' contents; these show the build carries them.
struct ArabicRightToLeftTests {
    /// The tables of text shown to a person. A build without the JIT or the feedback mail leaves some out.
    private static let tables = ["Localizable", "Feedback", "FollowX", "JIT", "WhatsNew", "WhatsNewJIT"]

    /// An argument of a format string, plain or positional.
    private static func argumentPattern() throws -> NSRegularExpression {
        try NSRegularExpression(pattern: "%(?:\\d+\\$)?@")
    }

    /// Every string of one table of the Arabic bundle: its plain values and each form of its plurals.
    private func values(inTable table: String) throws -> [(key: String, value: String)] {
        let path = try #require(Bundle.main.path(forResource: "ar", ofType: "lproj"), "no ar in the bundle")
        let bundle = try #require(Bundle(path: path))
        var found: [(key: String, value: String)] = []
        if let url = bundle.url(forResource: table, withExtension: "strings"),
            let strings = NSDictionary(contentsOf: url) as? [String: String]
        {
            found += strings.map { (key: $0.key, value: $0.value) }
        }
        if let url = bundle.url(forResource: table, withExtension: "stringsdict"),
            let plurals = NSDictionary(contentsOf: url) as? [String: Any]
        {
            for (key, entry) in plurals { found += Self.texts(in: entry).map { (key: key, value: $0) } }
        }
        return found
    }

    /// The text in an entry of a `.stringsdict`: its format, and each form of each variable.
    private static func texts(in entry: Any) -> [String] {
        if let text = entry as? String { return [text] }
        if let dictionary = entry as? [String: Any] { return dictionary.values.flatMap { texts(in: $0) } }
        return []
    }

    @Test(arguments: ArabicRightToLeftTests.tables)
    func theArabicTextUsesOnlyIsolatesAndIsolatesEveryArgument(table: String) throws {
        let strings = try values(inTable: table)
        if table == "Localizable" { try #require(!strings.isEmpty, "the Arabic bundle has no \(table) table") }
        let argument = try Self.argumentPattern()
        var problems: [String] = []
        for (key, value) in strings {
            let scalars = value.unicodeScalars
            if scalars.contains(where: {
                (0x202A...0x202E).contains($0.value) || $0.value == 0x2066 || $0.value == 0x2067
            }) {
                problems.append("\(key): a bidi embedding or override, or an isolate other than U+2068")
            }
            // A Latin name or unit kept as it is, with no Arabic letter in it, runs left to right and takes none.
            guard scalars.contains(where: { (0x0600...0x06FF).contains($0.value) }) else { continue }
            for match in argument.matches(in: value, range: NSRange(value.startIndex..., in: value)) {
                guard let range = Range(match.range, in: value) else { continue }
                let before = value[..<range.lowerBound].unicodeScalars.last
                let after = value[range.upperBound...].unicodeScalars.first
                if before != "\u{2068}" || after != "\u{2069}" {
                    problems.append("\(key): an argument that is not between U+2068 and U+2069")
                    break
                }
            }
        }
        #expect(problems.isEmpty, "\(table): \(problems.sorted())")
    }
}
