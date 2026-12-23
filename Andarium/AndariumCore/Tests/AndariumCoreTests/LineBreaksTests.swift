// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// Where a line must not end: after a number, before its unit, and inside a
/// quoted name in Chinese or Japanese.
@Suite struct LineBreaksTests {
    @Test func aFigureKeepsItsUnit() {
        #expect("Android needs 1.5 GiB free.".keepingTogether == "Android needs 1.5\u{00A0}GiB free.")
        #expect("820 MiB, 64 KiB and 2 TB".keepingTogether == "820\u{00A0}MiB, 64\u{00A0}KiB and 2\u{00A0}TB")
        #expect("6 vCPUs".keepingTogether == "6\u{00A0}vCPUs")
        #expect("1 vCPU".keepingTogether == "1\u{00A0}vCPU")
    }

    @Test func aSpaceThatIsNotBetweenANumberAndItsUnitStays() {
        #expect("About GiB of space".keepingTogether == "About GiB of space")
        #expect("2 gibberish".keepingTogether == "2 gibberish")
        #expect("2 GiBs".keepingTogether == "2 GiBs")
        #expect("room 4 and more".keepingTogether == "room 4 and more")
    }

    @Test func aQuotedNameKeepsItsCharactersTogether() {
        #expect("请在“设置”中打开".keepingTogether == "请在“设\u{2060}置”中打开")
        #expect("「啟動」會重試".keepingTogether == "「啟\u{2060}動」會重試")
        #expect("“位置情報”をオン".keepingTogether == "“位\u{2060}置\u{2060}情\u{2060}報”をオン")
        #expect("“マイク”".keepingTogether == "“マ\u{2060}イ\u{2060}ク”")
        #expect("“スクリーンタイム”".keepingTogether == "“ス\u{2060}ク\u{2060}リ\u{2060}ー\u{2060}ン\u{2060}タ\u{2060}イ\u{2060}ム”")
    }

    @Test func aNameKeepsTogetherUpToTheLimitAndNotBeyondIt() {
        let limit = String.quotedNameLimit
        let atLimit = String(repeating: "设", count: limit)
        let beyond = String(repeating: "设", count: limit + 1)
        #expect("“\(atLimit)”".keepingTogether == "“" + atLimit.map(String.init).joined(separator: "\u{2060}") + "”")
        #expect("「\(atLimit)」".keepingTogether == "「" + atLimit.map(String.init).joined(separator: "\u{2060}") + "」")
        #expect("“\(beyond)”".keepingTogether == "“\(beyond)”")
        #expect("「\(beyond)」".keepingTogether == "「\(beyond)」")
    }

    @Test func aPathArrowStaysWithTheNameBeforeIt() {
        #expect("在“设置”>“App”中".keepingTogether == "在“设\u{2060}置”\u{2060}>“App”中")
        #expect("「設定」>「郵件」".keepingTogether == "「設\u{2060}定」\u{2060}>「郵\u{2060}件」")
        #expect("“設定”＞“アプリ”".keepingTogether == "“設\u{2060}定”\u{2060}＞“ア\u{2060}プ\u{2060}リ”")
        #expect("Settings > Apps and “Files” > x".keepingTogether == "Settings > Apps and “Files” > x")
        #expect("a > b".keepingTogether == "a > b")
    }

    @Test func theChineseWordForATapStaysWhole() {
        #expect("轻点“拷贝”".keepingTogether == "轻\u{2060}点“拷\u{2060}贝”")
        #expect("點一下「拷貝」".keepingTogether == "點\u{2060}一\u{2060}下「拷\u{2060}貝」")
    }

    @Test func otherQuotedTextIsLeftAlone() {
        #expect("“Files”".keepingTogether == "“Files”")
        #expect("“iPhone储存空间”".keepingTogether == "“iPhone储存空间”")
        #expect("“一”".keepingTogether == "“一”")
        #expect(
            "“\(String(repeating: "名", count: String.quotedNameLimit + 1))”".keepingTogether
                == "“\(String(repeating: "名", count: String.quotedNameLimit + 1))”")
        #expect("plain text".keepingTogether == "plain text")
    }

    /// Every quoted Chinese or Japanese name of the String Catalogs is one
    /// the rule keeps together: a longer name added later fails here, and
    /// `quotedNameLimit` is then raised, instead of the name being cut across
    /// two lines on a narrow screen.
    @Test func everyQuotedNameOfTheCatalogsIsKeptTogether() throws {
        let names = try Self.quotedNamesOfTheCatalogs()
        #expect(names.count > 100)
        let longest = names.map { $0.name.count }.max() ?? 0
        #expect(longest >= 8)
        for found in names {
            let quoted = found.open + found.name + found.close
            let joined = found.open + found.name.map(String.init).joined(separator: "\u{2060}") + found.close
            #expect(quoted.keepingTogether == joined, "\(found.catalog) \(found.language): \(quoted)")
        }
        #expect(longest <= String.quotedNameLimit, "the longest quoted name has \(longest) characters")
    }

    @Test func markingTwiceChangesNothingMore() {
        let text = "请在“设置”>“App”中释放1.5 GiB，或在「設定」中。"
        #expect(text.keepingTogether.keepingTogether == text.keepingTogether)
    }

    @Test func nothingVisibleChanges() {
        let text = "此装置仅剩820 MiB可用空间。请在“设置”中释放空间。"
        let marked = text.keepingTogether
        #expect(marked != text)
        let plain = marked.replacingOccurrences(of: "\u{00A0}", with: " ").replacingOccurrences(
            of: "\u{2060}", with: "")
        #expect(plain == text)
    }

    /// A quoted name of Han, Hiragana or Katakana in one text of a catalog.
    struct QuotedName {
        let catalog: String
        let language: String
        let open: String
        let name: String
        let close: String
    }

    /// The quoted names of the catalogs whose text the app puts on the
    /// screen (`Andarium/Localization`, less the Info.plist and Siri phrase
    /// catalogs, which iOS shows) and the catalog of this package.
    static func quotedNamesOfTheCatalogs() throws -> [QuotedName] {
        var root = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { root.deleteLastPathComponent() }
        let folder = root.appending(path: "Andarium/Localization")
        var files = try FileManager.default.contentsOfDirectory(at: folder, includingPropertiesForKeys: nil)
            .filter {
                $0.pathExtension == "xcstrings"
                    && !["InfoPlist", "AppShortcuts"].contains($0.deletingPathExtension().lastPathComponent)
            }
        files.append(root.appending(path: "Andarium/AndariumCore/Sources/AndariumCore/Resources/Localizable.xcstrings"))
        let name = "[\\p{Han}\\p{Hiragana}\\p{Katakana}\u{30FC}]{2,}"
        let patterns = try ["\u{201C}": "\u{201D}", "\u{300C}": "\u{300D}"].map { open, close in
            (open, close, try NSRegularExpression(pattern: "\(open)(\(name))\(close)"))
        }
        var found: [QuotedName] = []
        for file in files {
            let catalog = try JSONSerialization.jsonObject(with: Data(contentsOf: file)) as? [String: Any]
            let strings = catalog?["strings"] as? [String: Any] ?? [:]
            for (_, entry) in strings {
                let localizations = (entry as? [String: Any])?["localizations"] as? [String: Any] ?? [:]
                for (language, localization) in localizations {
                    for text in Self.values(in: localization) {
                        for (open, close, pattern) in patterns {
                            for match in pattern.matches(in: text, range: NSRange(text.startIndex..., in: text)) {
                                guard let range = Range(match.range(at: 1), in: text) else { continue }
                                found.append(
                                    QuotedName(
                                        catalog: file.lastPathComponent, language: language, open: open,
                                        name: String(text[range]), close: close))
                            }
                        }
                    }
                }
            }
        }
        return found
    }

    /// Every string a localization holds under a `value` key: its text, the
    /// forms of a plural and the pieces a substitution names.
    private static func values(in node: Any) -> [String] {
        if let dictionary = node as? [String: Any] {
            return dictionary.flatMap { key, value -> [String] in
                if key == "value", let text = value as? String { return [text] }
                return values(in: value)
            }
        }
        if let list = node as? [Any] { return list.flatMap { values(in: $0) } }
        return []
    }
}
