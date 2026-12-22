// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

private final class Anchor {}

/// The package's words in each language of Andarium. The lookup names the
/// language itself, so the result does not depend on the language of the
/// machine the tests run on, and it reads the resource bundle the package
/// ships: a language whose catalog did not make it into the package fails
/// here.
private enum Say {
    /// The languages besides English; a language joins here in the commit that adds its catalog.
    static let translated = ["ja", "zh-Hans", "zh-Hant", "es", "ar", "pt-BR", "ru", "tr", "uk", "de", "fr", "vi", "pl", "ko"]
    static let languages = ["en"] + translated

    /// The package's resource bundle: SwiftPM and Xcode both put it beside the
    /// test bundle.
    static let resources: URL = Bundle(for: Anchor.self).bundleURL
        .deletingLastPathComponent().appendingPathComponent("AndariumCore_AndariumCore.bundle")

    static func text(_ value: String.LocalizationValue, in language: String) -> String {
        String(localized: LocalizedStringResource(
            value, locale: Locale(identifier: language), bundle: .atURL(resources)))
    }

    /// Foundation isolates each argument of a string it formats for a language that reads right to left, and the
    /// Arabic catalog does it itself where a string is formatted without Foundation's help, so an argument comes
    /// out between two pairs of isolates. They read as one; the tests compare the text with one pair.
    static func isolatedOnce(_ text: String) -> String {
        text.replacingOccurrences(of: "\u{2068}\u{2068}", with: "\u{2068}")
            .replacingOccurrences(of: "\u{2069}\u{2069}", with: "\u{2069}")
    }

    /// A string that has a name for its key and the English as its default.
    static func named(_ key: StaticString, _ value: String.LocalizationValue, in language: String) -> String {
        String(localized: LocalizedStringResource(
            key, defaultValue: value, locale: Locale(identifier: language), bundle: .atURL(resources)))
    }
}

@Suite struct LocalizationTests {
    @Test func theResourceBundleCarriesEveryLanguage() throws {
        let bundle = try #require(Bundle(url: Say.resources))
        let found = Set(bundle.localizations)
        for language in Say.languages where language != "en" {
            #expect(found.contains(language), "\(language) is not in \(found.sorted())")
        }
    }

    @Test(arguments: Say.translated)
    func aWordOfTheModelIsTranslated(language: String) {
        let english = Say.text("This virtual machine cannot start", in: "en")
        #expect(english == "This virtual machine cannot start")
        let translated = Say.text("This virtual machine cannot start", in: language)
        #expect(translated != english, "\(language) says it in English")
        #expect(!translated.isEmpty)
    }

    @Test func englishCountsVcpusInOneForm() {
        #expect(Say.text("\(1) vCPUs", in: "en") == "1 vCPU")
        #expect(Say.text("\(6) vCPUs", in: "en") == "6 vCPUs")
    }

    @Test func japaneseAndChineseCountVcpusWithoutPluralForms() {
        #expect(Say.text("\(1) vCPUs", in: "ja") == "1 vCPU")
        #expect(Say.text("\(6) vCPUs", in: "ja") == "6 vCPU")
        #expect(Say.text("\(1) vCPUs", in: "zh-Hans") == "1个vCPU")
        #expect(Say.text("\(6) vCPUs", in: "zh-Hans") == "6个vCPU")
        #expect(Say.text("\(6) vCPUs", in: "zh-Hant") == "6個vCPU")
    }

    @Test func spanishCountsVcpusWithTheUnitUnchanged() {
        #expect(Say.text("\(1) vCPUs", in: "es") == "1 vCPU")
        #expect(Say.text("\(6) vCPUs", in: "es") == "6 vCPU")
    }

    /// Every one of Arabic's six forms keeps the unit and the digits: no form says the number in words. A
    /// no-break space (U+00A0) keeps the two on one line.
    @Test func arabicCountsVcpusInEveryFormWithTheUnitUnchanged() {
        for count in [0, 1, 2, 3, 11, 100] {
            #expect(Say.text("\(count) vCPUs", in: "ar") == "\(count)\u{00A0}vCPU", "\(count)")
        }
    }

    @Test func sentencesAreSeparatedAsTheLanguageWritesThem() {
        let first = "First.", second = "Second."
        #expect(Say.named("sentence.join", "\(first) \(second)", in: "en") == "First. Second.")
        #expect(Say.named("sentence.join", "\(first) \(second)", in: "es") == "First. Second.")
        // Arabic opens with the right-to-left mark and isolates each sentence.
        #expect(
            Say.isolatedOnce(Say.named("sentence.join", "\(first) \(second)", in: "ar"))
                == "\u{200F}\u{2068}First.\u{2069} \u{2068}Second.\u{2069}")
        for language in ["ja", "zh-Hans", "zh-Hant"] {
            #expect(Say.named("sentence.join", "\(first) \(second)", in: language) == "First.Second.", "\(language)")
        }
    }

    @Test func spokenListsAreSeparatedAsTheLanguageWritesThem() {
        let first = "One", second = "Two"
        #expect(Say.named("list.join", "\(first), \(second)", in: "en") == "One, Two")
        #expect(Say.named("list.join", "\(first), \(second)", in: "es") == "One, Two")
        #expect(
            Say.isolatedOnce(Say.named("list.join", "\(first), \(second)", in: "ar"))
                == "\u{200F}\u{2068}One\u{2069}\u{060C} \u{2068}Two\u{2069}")
        #expect(Say.named("list.join", "\(first), \(second)", in: "ja") == "One、Two")
        #expect(Say.named("list.join", "\(first), \(second)", in: "zh-Hans") == "One、Two")
        #expect(Say.named("list.join", "\(first), \(second)", in: "zh-Hant") == "One、Two")
    }

    @Test func joiningNothingOrOneSentenceAddsNothing() {
        #expect(Sentences.join([]) == "")
        #expect(Sentences.join("Only.") == "Only.")
        #expect(ListWords.join([]) == "")
        #expect(ListWords.join(["Only"]) == "Only")
    }
}
