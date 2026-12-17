// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// A line built from Arabic words and a figure with a Latin unit: only a
/// language that reads right to left changes it.
@Suite struct MixedDirectionTextTests {
    @Test func aLineInALeftToRightLanguageIsTheJoinedParts() {
        for language in ["en", "de", "es", "ja", "zh-Hans", "zh-Hant", "ko", "fr", "pt-BR"] {
            #expect(MixedDirectionText.line(["sample.apk", "40 B"], language: language) == "sample.apk \u{00B7} 40 B")
            #expect(MixedDirectionText.line(["480 dpi"], language: language) == "480 dpi")
            #expect(
                MixedDirectionText.line(["480 dpi", "Native"], separator: "\u{00A0}\u{00B7} ", language: language)
                    == "480 dpi\u{00A0}\u{00B7} Native")
        }
    }

    @Test func aLineInArabicStartsRightToLeftAndKeepsEachPartWhole() {
        let line = MixedDirectionText.line(["ملف واحد", "40 B"], language: "ar")
        #expect(line == "\u{200F}\u{2068}ملف واحد\u{2069} \u{00B7} \u{2068}40 B\u{2069}")
        #expect(
            MixedDirectionText.line(["480 dpi", "الأصلية"], separator: "\u{00A0}\u{00B7} ", language: "ar")
                == "\u{200F}\u{2068}480 dpi\u{2069}\u{00A0}\u{00B7} \u{2068}الأصلية\u{2069}")
    }

    @Test func everyLanguageThatReadsRightToLeftIsolatesAndOtherScriptsDoNot() {
        for language in ["ar", "ar-AE", "ar-SA", "he", "fa", "ur"] {
            #expect(MixedDirectionText.readsRightToLeft(language), "\(language)")
            #expect(MixedDirectionText.line(["a", "b"], language: language).hasPrefix("\u{200F}\u{2068}a\u{2069}"))
        }
        for language in ["en", "en-US", "de", "ja", "zh-Hans", "ru", "hi", "th"] {
            #expect(!MixedDirectionText.readsRightToLeft(language), "\(language)")
        }
    }

    @Test func aLineWithNoPartsIsEmpty() {
        for language in ["en", "ar"] { #expect(MixedDirectionText.line([], language: language).isEmpty) }
    }

    @Test func theAppLanguageIsOneTheBundleNames() {
        #expect(!MixedDirectionText.appLanguage.isEmpty)
        let parts = ["a", "b"]
        #expect(
            MixedDirectionText.line(parts)
                == MixedDirectionText.line(parts, language: MixedDirectionText.appLanguage))
    }
}
