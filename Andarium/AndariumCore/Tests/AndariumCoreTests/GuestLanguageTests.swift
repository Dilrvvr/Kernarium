// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

struct GuestLanguageTests {
    struct Mapping: Sendable, CustomTestStringConvertible {
        let ios: String
        let android: String
        var testDescription: String { "\(ios) -> \(android)" }
    }

    /// What iOS lists as a language, and the tag Android's own language list
    /// has for it. The first rows are the languages Andarium itself speaks.
    static let mappings: [Mapping] =
        ([
            // Andarium's languages, as iOS spells them with and without a region.
            ("en", "en-US"), ("en-US", "en-US"), ("en-GB", "en-GB"), ("en-AU", "en-AU"),
            ("zh-Hans", "zh-Hans-CN"), ("zh-Hans-CN", "zh-Hans-CN"), ("zh-CN", "zh-Hans-CN"), ("zh", "zh-Hans-CN"),
            ("zh-Hant", "zh-Hant-TW"), ("zh-Hant-TW", "zh-Hant-TW"), ("zh-TW", "zh-Hant-TW"),
            ("ja", "ja"), ("ja-JP", "ja"),
            ("es", "es-ES"), ("es-ES", "es-ES"),
            // Russian, Turkish, Ukrainian, German, French, Vietnamese, Polish and Korean, the same way; the
            // region of a language Android lists with one is left out, and a region of the person's own that
            // Android has no pair for gives the language's usual one.
            ("ru-RU", "ru-RU"), ("ru-KZ", "ru-KZ"), ("ru-JP", "ru-RU"), ("tr-TR", "tr-TR"), ("tr-US", "tr-TR"),
            ("uk-UA", "uk"), ("uk-US", "uk"), ("de-DE", "de-DE"), ("de-JP", "de-DE"), ("fr-FR", "fr-FR"),
            ("fr-BE", "fr-BE"), ("fr-JP", "fr-FR"), ("vi-VN", "vi"), ("vi-US", "vi"), ("pl", "pl"),
            ("pl-DE", "pl"), ("ko-US", "ko-KR"),
            // Chinese: the script decides, the region only when Android lists the pair.
            ("zh-HK", "zh-Hant-HK"), ("zh-Hant-HK", "zh-Hant-HK"), ("zh-MO", "zh-Hant-MO"),
            ("zh-Hans-SG", "zh-Hans-SG"), ("zh-Hans-HK", "zh-Hans-HK"), ("zh-SG", "zh-Hans-SG"),
            ("zh-Hant-CN", "zh-Hant-TW"), ("zh-Hans-US", "zh-Hans-CN"), ("zh-Hant-US", "zh-Hant-TW"),
            // The region of the person's Settings is not always one Android lists.
            ("ja-US", "ja"), ("de-US", "de-DE"), ("fr-US", "fr-FR"), ("en-JP", "en-JP"), ("en-001", "en-US"),
            ("en-150", "en-US"), ("en-DE", "en-DE"),
            // Spanish and Portuguese.
            ("es-419", "es-US"), ("es-MX", "es-MX"), ("es-US", "es-US"), ("es-AR", "es-AR"), ("es-JP", "es-ES"),
            ("pt", "pt-BR"), ("pt-BR", "pt-BR"), ("pt-PT", "pt-PT"), ("pt-US", "pt-BR"),
            // Other European languages with several regions.
            ("de", "de-DE"), ("de-AT", "de-AT"), ("de-CH", "de-CH"), ("fr", "fr-FR"), ("fr-CA", "fr-CA"),
            ("fr-CH", "fr-CH"), ("it", "it-IT"), ("it-CH", "it-CH"), ("nl-BE", "nl-BE"), ("ru", "ru-RU"),
            ("ko", "ko-KR"), ("ko-KR", "ko-KR"), ("tr", "tr-TR"), ("vi", "vi"), ("ca", "ca-ES"), ("ca-AD", "ca-AD"),
            ("fur", "fur"), ("ast", "ast"), ("cy-GB", "cy"), ("be", "be"), ("uk", "uk"), ("pl-PL", "pl"),
            // A language the table has with a script: the script is the one iOS names or implies.
            ("az", "az-Latn"), ("az-AZ", "az-Latn"), ("az-Latn-AZ", "az-Latn"), ("az-Latn", "az-Latn"),
            // Right-to-left languages.
            ("ar", "ar-EG"), ("ar-AE", "ar-AE"), ("ar-SA", "ar-SA"), ("ar-US", "ar-EG"),
            ("he", "he"), ("he-IL", "he"), ("fa", "fa-IR"), ("fa-IR", "fa-IR"), ("fa-AF", "fa-AF"),
            ("ckb", "ckb-IQ"), ("ckb-IR", "ckb-IR"),
            // Codes the platform, or an older iOS, spells differently from Android's own tags.
            ("iw", "he"), ("iw-IL", "he"), ("in", "id"), ("in-ID", "id"), ("id", "id"),
            ("nn", "nn"), ("nn-NO", "nn"),
            // Languages Android has and the Setup Wizard shows in English: the guest starts in them, the
            // wizard's own pages in English and the rest of Android in the language.
            ("nb", "nb-NO"), ("nb-NO", "nb-NO"), ("nb-SJ", "nb-SJ"), ("no", "nb-NO"), ("no-NO", "nb-NO"),
            ("fi", "fi"), ("fi-FI", "fi"), ("sv", "sv-SE"), ("sv-FI", "sv-FI"), ("hi", "hi"), ("hi-IN", "hi"),
            ("th", "th"), ("th-TH", "th"), ("af", "af-ZA"), ("af-NA", "af-NA"), ("hr", "hr-HR"), ("hr-BA", "hr-BA"),
            ("ur", "ur-PK"), ("ur-IN", "ur-IN"), ("kk", "kk"), ("lt", "lt"), ("lv", "lv"), ("gl", "gl"),
            ("eu", "eu"), ("fil", "fil"), ("fil-PH", "fil"), ("tl", "fil"), ("tl-PH", "fil"),
            ("bs", "bs-Latn"), ("bs-BA", "bs-Latn"), ("uz", "uz-Latn"), ("uz-UZ", "uz-Latn"),
            ("pa", "pa-Guru"), ("pa-IN", "pa-Guru"), ("pa-Guru-IN", "pa-Guru"),
            // A language the table has without a script serves its usual script, named or implied, in any region.
            ("kk-KZ", "kk"), ("kk-Cyrl", "kk"), ("kk-Cyrl-CN", "kk"), ("mn", "mn"), ("mn-MN", "mn"),
            ("mn-Cyrl-CN", "mn"), ("ky", "ky"), ("ky-KG", "ky"), ("ky-Cyrl-TR", "ky"),
            // Serbian has two scripts: the one iOS names or implies, with its region.
            ("sr", "sr-Cyrl-RS"), ("sr-RS", "sr-Cyrl-RS"), ("sr-Cyrl", "sr-Cyrl-RS"), ("sr-Cyrl-ME", "sr-Cyrl-ME"),
            ("sr-Latn", "sr-Latn-RS"), ("sr-Latn-RS", "sr-Latn-RS"), ("sr-ME", "sr-Latn-ME"),
            ("sr-Latn-BA", "sr-Latn-BA"),
            // How the tag is written.
            ("en_US", "en-US"), ("EN-us", "en-US"), ("ja-JP@calendar=japanese", "ja"),
            ("en-US-u-nu-latn", "en-US"), ("ar-EG-u-nu-arab", "ar-EG"), ("de-DE-x-private", "de-DE"),
            ("zh-Hant-TW@collation=stroke", "zh-Hant-TW"), ("de-AT-u-ca-gregory", "de-AT"),
            ("de-at", "de-AT"), ("fr_ca", "fr-CA"), ("zh-hant-hk", "zh-Hant-HK"), ("ZH_HANS_sg", "zh-Hans-SG"),
        ] as [(String, String)]).map { Mapping(ios: $0.0, android: $0.1) }

    @Test(arguments: mappings)
    func iOSLanguageMapsToAndroidsList(row: Mapping) {
        #expect(GuestLanguage.androidTag(for: row.ios) == row.android)
    }

    @Test func atLeastThirtyCasesAndEveryOneIsAValidBootTag() {
        #expect(Self.mappings.count >= 30)
        for row in Self.mappings {
            #expect(GuestLanguage.bootTag(row.android) == row.android, "\(row.android)")
        }
    }

    @Test(arguments: [
        "tlh", "xx", "mul", "und", "zzz", "yi", "en-", "-", "", "!!!", "english", "e", "en US", "1234", "日本語",
    ])
    func aLanguageAndroidLacksHasNoTag(tag: String) {
        #expect(GuestLanguage.androidTag(for: tag) == nil)
    }

    /// Languages and scripts Android's language list names and its framework has no text in: a guest started
    /// in one would be in English with that language chosen.
    static let lacking = [
        "ga", "ga-IE", "yue", "yue-Hant-HK", "yue-Hans-CN", "ps", "ps-AF", "ak", "agq", "chr", "ee", "kok", "ks", "sd",
        // The script is the one the framework lacks, whatever it has for the language.
        "pa-Arab", "pa-Arab-PK", "pa-PK", "uz-Arab", "uz-Cyrl", "az-Cyrl", "bs-Cyrl", "hi-Latn",
        // A language the table holds without a script, written in another script.
        "ja-Latn", "de-Cyrl", "ar-Latn", "ko-Arab",
        // A region that implies another script than the one the table's language has (Android's
        // Kazakh, Mongolian and Kyrgyz are Cyrillic; there they are Arabic, Mongolian, Latin).
        "kk-CN", "kk-Arab", "kk-Arab-CN", "mn-CN", "mn-Mong", "mn-Mong-CN", "ky-CN", "ky-TR",
    ]

    @Test(arguments: lacking)
    func aLanguageOrScriptAndroidLacksIsLeftOut(tag: String) {
        #expect(GuestLanguage.androidTag(for: tag) == nil, "\(tag)")
    }

    @Test func aLanguageAndroidLacksIsSkippedForTheNextOne() {
        // Cantonese and Irish are in Android's `supported_locales`, and its framework has no text for them:
        // German is the first language the guest can start in.
        #expect(GuestLanguage.firstAndroidTag(in: ["yue-Hant-HK", "de-DE"]) == "de-DE")
        #expect(GuestLanguage.firstAndroidTag(in: ["ga-IE", "de-DE"]) == "de-DE")
        #expect(GuestLanguage.firstAndroidTag(in: ["ps-AF", "yue-Hant-HK", "fi-FI"]) == "fi")
        // The script is never swapped for the language's other one.
        #expect(GuestLanguage.firstAndroidTag(in: ["pa-Arab", "uz-Cyrl", "en-US"]) == "en-US")
        #expect(GuestLanguage.firstAndroidTag(in: ["pa-Arab", "ga-IE"]) == nil)
    }

    @Test(arguments: ["kk-CN", "mn-CN", "ky-CN", "ky-TR"])
    func aRegionThatImpliesAnotherScriptSkipsTheLanguageForTheNextOne(tag: String) {
        // The table's key for these is the language alone, which is its usual (Cyrillic) script.
        #expect(GuestLanguage.firstAndroidTag(in: [tag, "de-DE"]) == "de-DE", "\(tag)")
        #expect(GuestLanguage.firstAndroidTag(in: [tag]) == nil, "\(tag)")
    }

    @Test func aLanguageTheWizardShowsInEnglishIsStillTheLanguageTheGuestStartsIn() {
        // Bokmål, Serbian and Finnish are first in the person's list: the guest starts in the first of them.
        #expect(GuestLanguage.firstAndroidTag(in: ["nb-NO", "sr-RS", "fi-FI", "de-DE"]) == "nb-NO")
        #expect(GuestLanguage.firstAndroidTag(in: ["sr-Latn-RS", "en-US"]) == "sr-Latn-RS")
        #expect(GuestLanguage.firstAndroidTag(in: ["hi-IN", "en-IN"]) == "hi")
        #expect(
            tag(kind: .firstStart, firstBootPending: true, systemLanguages: ["fi-FI", "en-FI"]) == "fi")
    }

    @Test func theTableHoldsLanguagesAsTheirScriptAndRegionsAndNothingElse() {
        let rows = GuestLanguage.androidLanguages.split(separator: "\n").map { $0.split(separator: ":") }
        #expect(rows.count > 60)
        #expect(rows.allSatisfy { $0.count == 2 })
        let keys = rows.map { String($0[0]) }
        #expect(keys == keys.sorted() && Set(keys).count == keys.count, "one row per language, in order")
        for row in rows where row.count == 2 {
            #expect(GuestLanguage.bootTag(String(row[0]) + "-AA") != nil, "\(row[0])")
            for region in row[1].split(separator: " ") {
                #expect(GuestLanguage.bootTag("aa-" + region) != nil, "\(row[0]):\(region)")
                // A region a person's tag can reach: one of another script than the row's never is.
                #expect(GuestLanguage.androidTag(for: "\(row[0])-\(region)") != nil, "\(row[0]):\(region)")
            }
        }
        // Every language Andarium itself is in.
        for language in ShippedLanguages.all {
            // The table is of languages and scripts: Brazil is a region of Portuguese.
            let key = language == "pt-BR" ? "pt" : language
            #expect(keys.contains(key), "\(key)")
        }
        // The languages the Setup Wizard has no text in, which the framework has.
        for key in [
            "fi", "nb", "hi", "th", "sr-Latn", "sr-Cyrl", "af", "hr", "lt", "lv", "ur", "gl", "eu", "kk", "fil",
        ] {
            #expect(keys.contains(key), "\(key)")
        }
        // What the framework lacks.
        for key in ["ga", "yue-Hant", "yue-Hans", "ps"] { #expect(!keys.contains(key), "\(key)") }
    }

    @Test func theFirstLanguageAndroidHasWins() {
        #expect(GuestLanguage.firstAndroidTag(in: ["tlh", "ja-JP", "en-US"]) == "ja")
        #expect(GuestLanguage.firstAndroidTag(in: ["ar-AE", "en-US"]) == "ar-AE")
        #expect(GuestLanguage.firstAndroidTag(in: ["zh-Hant-TW", "ja-JP"]) == "zh-Hant-TW")
        #expect(GuestLanguage.firstAndroidTag(in: ["xx", "yi-US", "es-419"]) == "es-US")
        #expect(GuestLanguage.firstAndroidTag(in: ["tlh", "xx"]) == nil)
        #expect(GuestLanguage.firstAndroidTag(in: []) == nil)
    }

    @Test func aTagNoOneCouldReadIsSkippedNotPassedOn() {
        #expect(GuestLanguage.firstAndroidTag(in: ["", "en-US-x-a b", "de-CH"]) == "de-CH")
        #expect(GuestLanguage.firstAndroidTag(in: ["en-US,ja-JP"]) == nil)
        #expect(GuestLanguage.firstAndroidTag(in: [String(repeating: "a", count: 4096)]) == nil)
    }

    // MARK: The tag the boot request carries

    /// The golden tags of the language contract (`tests/unit/andarium/fixtures/language-tags.txt`), which the host's
    /// C++ test and the guest script's test read too.
    struct Golden: Sendable, CustomTestStringConvertible {
        let valid: Bool
        let tag: String
        var testDescription: String { "\(valid ? "valid" : "invalid") \(tag)" }
    }

    static let golden: [Golden] = {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/language-tags.txt")
        guard let text = try? String(contentsOf: url, encoding: .utf8) else { fatalError("the language fixture") }
        return text.split(separator: "\n", omittingEmptySubsequences: true).compactMap { line in
            guard !line.hasPrefix("#"), let tab = line.firstIndex(of: "\t") else { return nil }
            let kind = line[..<tab]
            precondition(kind == "valid" || kind == "invalid", "\(line)")
            return Golden(valid: kind == "valid", tag: String(line[line.index(after: tab)...]))
        }
    }()

    @Test(arguments: golden)
    func everyGoldenTagIsJudgedAsTheFileSaysItIs(row: Golden) {
        #expect((GuestLanguage.bootTag(row.tag) != nil) == row.valid)
        #expect(GuestLanguage.bootTag(row.tag) == (row.valid ? row.tag : nil))
    }

    @Test func theFileHoldsBothKindsOfCase() {
        #expect(Self.golden.filter(\.valid).count >= 12)
        #expect(Self.golden.filter { !$0.valid }.count >= 40)
    }

    // What the file cannot hold: a newline, a NUL, a tab and other control characters, and text that is not ASCII.
    @Test(arguments: [
        "en-US\n", "en-US\0", "en\0US", "\0", "en-US\t", "en-US\r", "énUS", "en-Ü", "ja\u{200B}", "e\u{FFFD}n", "",
        "en-US\u{0301}",
    ])
    func controlCharactersAndNonAsciiAreRefused(tag: String) {
        #expect(GuestLanguage.bootTag(tag) == nil)
    }

    @Test func theLongestTagAndroidListsFits() {
        // `yue-Hant-HK` and `kok-Deva-IN` are the longest; the bound has room for no more than a script and a region.
        #expect("yue-Hant-HK".count <= GuestLanguage.maximumLength)
        #expect(GuestLanguage.bootTag("yue-Hant-HK") != nil)
        #expect(GuestLanguage.bootTag("abc-Abcd-AB-") == nil)
        #expect(GuestLanguage.bootTag(String(repeating: "a", count: GuestLanguage.maximumLength + 1)) == nil)
    }

    // MARK: When a start carries it

    private func tag(
        kind: BootKind, mode: StartMode = .normal, firstBootPending: Bool, safeBoot: Bool = false,
        systemLanguages: [String] = ["ja-JP", "en-US"]
    ) -> String? {
        GuestLanguage.forStart(
            kind: kind, mode: mode, firstBootPending: firstBootPending, safeBoot: safeBoot,
            systemLanguages: systemLanguages)
    }

    @Test func aNewGuestThatHasNotFinishedItsFirstStartIsGivenTheLanguage() {
        #expect(tag(kind: .firstStart, firstBootPending: true) == "ja")
    }

    @Test func theRetryOfAFirstStartThatEndedBeforeAndroidWasUpIsGivenTheLanguageToo() {
        // The data disk exists then, so the start's kind is `.normal`; the marker says the first boot is unfinished.
        #expect(tag(kind: .normal, firstBootPending: true) == "ja")
    }

    @Test func aGuestPastItsFirstStartIsNeverGivenOne() {
        // The marker is gone once the first boot completed: a normal start, an app or Android update, a restart and
        // a start from a restored snapshot all find none.
        for kind in [BootKind.normal, .firstStart, .upgrade, .restart, .recovery] {
            #expect(tag(kind: kind, firstBootPending: false) == nil, "\(kind)")
        }
        // An update or a restart is not a first start even where a marker is left.
        for kind in [BootKind.upgrade, .restart, .recovery] {
            #expect(tag(kind: kind, firstBootPending: true) == nil, "\(kind)")
        }
    }

    @Test func recoveryAndSafeModeAreNeverGivenOne() {
        #expect(tag(kind: .firstStart, mode: .recovery, firstBootPending: true) == nil)
        #expect(tag(kind: .recovery, mode: .recovery, firstBootPending: true) == nil)
        #expect(tag(kind: .firstStart, firstBootPending: true, safeBoot: true) == nil)
    }

    @Test func noLanguageAndroidHasMeansNothingIsPassed() {
        #expect(tag(kind: .firstStart, firstBootPending: true, systemLanguages: ["tlh", "xx"]) == nil)
        #expect(tag(kind: .firstStart, firstBootPending: true, systemLanguages: []) == nil)
        #expect(tag(kind: .firstStart, firstBootPending: true, systemLanguages: ["tlh", "de-AT"]) == "de-AT")
    }

    @Test func theSystemsListBeatsTheOneWithAnAppLanguageFirst() {
        // Settings can give Andarium a language of its own: the preferred languages then start with it.
        #expect(GuestLanguage.systemLanguages(system: ["de-DE", "en-DE"], preferred: ["ja-JP"]) == ["de-DE", "en-DE"])
        var asked = false
        _ = GuestLanguage.systemLanguages(
            system: ["de-DE"],
            preferred: {
                asked = true; return []
            }())
        #expect(!asked, "the preferred languages are not read when the system has a list")
        // The first language of the person's list is the one an Android start would take.
        #expect(
            tag(
                kind: .firstStart, firstBootPending: true,
                systemLanguages: GuestLanguage.systemLanguages(system: ["de-DE", "en-DE"], preferred: ["ja-JP"]))
                == "de-DE")
    }

    @Test func aPhoneWithoutASystemListGivesThePreferredLanguages() {
        let preferred = ["de-DE", "en-US"]
        #expect(GuestLanguage.systemLanguages(system: nil, preferred: preferred) == preferred)
        #expect(GuestLanguage.systemLanguages(system: [String](), preferred: preferred) == preferred)
        #expect(GuestLanguage.systemLanguages(system: "ja-JP", preferred: preferred) == preferred)
        #expect(GuestLanguage.systemLanguages(system: [1, 2], preferred: preferred) == preferred)
    }

    @Test func theSystemsDefaultReadGivesAListAndNeverAnEmptyOne() {
        // The default lookup reads through a domain of its own, so an app's language never reaches it; where
        // the domain gives nothing, the app's preferred languages stand in.
        #expect(!GuestLanguage.systemLanguages().isEmpty)
        let own = UserDefaults(suiteName: GuestLanguage.systemLanguagesSuite)
        #expect(own != nil, "the suite name is no application's own")
        #expect(own?.persistentDomain(forName: GuestLanguage.systemLanguagesSuite)?["AppleLanguages"] == nil)
    }

    @Test func theSystemListIsReadInPreferenceOrder() {
        #expect(tag(kind: .firstStart, firstBootPending: true, systemLanguages: ["ar-AE", "en-US"]) == "ar-AE")
        #expect(
            tag(kind: .firstStart, firstBootPending: true, systemLanguages: ["zh-Hant-TW", "ja-JP"]) == "zh-Hant-TW")
    }
}
