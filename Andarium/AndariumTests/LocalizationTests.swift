// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// The application ships its String Catalogs in every language. Each lookup
/// names its language, so the result does not depend on the language of the
/// device or Simulator the tests run on, and each reads the bundle the
/// application ships. `tests/tooling/andarium` checks the catalogs' contents;
/// these show the build carries them.
struct LocalizationTests {
    private static let languages = ShippedLanguages.translated
    /// The languages whose words the owner approved cell by cell.
    private static let approvedLanguages = ["ja", "zh-Hans", "zh-Hant"]

    private func text(_ key: String.LocalizationValue, table: String? = nil, in language: String) -> String {
        String(localized: LocalizedStringResource(
            key, table: table, locale: Locale(identifier: language), bundle: .main))
    }

    /// The scheme's Test action pins English, so the tests that read the words
    /// the application says do not depend on the language of the device. When
    /// this fails, so will they: the pin is gone or not taken.
    @Test func theTestsRunInEnglish() {
        #expect(Bundle.main.preferredLocalizations.first == "en", "\(Bundle.main.preferredLocalizations)")
        #expect(Locale.preferredLanguages.first?.hasPrefix("en") == true, "\(Locale.preferredLanguages)")
    }

    @Test func theApplicationShipsEveryLanguage() {
        let shipped = Set(Bundle.main.localizations)
        for language in ShippedLanguages.all {
            #expect(shipped.contains(language), "\(language) is not in \(shipped.sorted())")
        }
    }

    @Test(arguments: LocalizationTests.languages)
    func aScreenIsTranslated(language: String) {
        #expect(text("Virtual machine", in: "en") == "Virtual machine")
        #expect(text("Virtual machine", in: language) != "Virtual machine", "\(language) says it in English")
    }

    /// Each word of the Camera setting reads in the language, not in English:
    /// the switch's reasons, its alerts and the notes under Capabilities.
    @Test(arguments: LocalizationTests.languages)
    func theCameraWordsAreTranslated(language: String) {
        let words: [String.LocalizationValue] = [
            "Camera", "Not allowed in Settings", "Restricted on this device",
            "This device has no camera to share.",
            "Camera paused while other apps are on screen", "Allow camera access",
            "Turn on Camera for Andarium in Settings.",
            "Camera is restricted",
            "Screen Time or a profile on this device doesn\u{2019}t allow it.",
            "Andarium is not allowed to use the camera. Turning this on offers to open Settings.",
            "The camera is restricted on this device. Turning this on explains why.",
        ]
        for word in words {
            let english = text(word, in: "en")
            // Vietnamese says "Camera", as English does.
            if language == "vi" && english == "Camera" { continue }
            #expect(text(word, in: language) != english, "\(language) shows \"\(english)\" in English")
        }
    }

    /// The note beneath the JIT status on Home is in the `JIT` table: it reads
    /// in the language, not in English, and keeps the name JIT.
    @Test(arguments: LocalizationTests.languages)
    func theJitNoteIsTranslatedAndKeepsTheName(language: String) {
        let key: String.LocalizationValue = "JIT is experimental: faster at heavy work, but apps may start more slowly."
        let english = text(key, table: "JIT", in: "en")
        #expect(english == "JIT is experimental: faster at heavy work, but apps may start more slowly.")
        let translated = text(key, table: "JIT", in: language)
        #expect(translated != english, "\(language) says it in English")
        #expect(translated.contains("JIT"), "\(language) lost the name JIT: \(translated)")
    }

    @Test func aCountIsPluralInEnglishAndSpanishAndInOneFormInTheOthers() {
        #expect(text("\(1) snapshots", in: "en") == "1 snapshot")
        #expect(text("\(3) snapshots", in: "en") == "3 snapshots")
        #expect(text("\(1) snapshots", in: "es") == "1 instantánea")
        #expect(text("\(3) snapshots", in: "es") == "3 instantáneas")
        for language in Self.approvedLanguages {
            let one = text("\(1) snapshots", in: language), three = text("\(3) snapshots", in: language)
            #expect(one.contains("1") && three.contains("3"), "\(language): \(one), \(three)")
            #expect(one.replacingOccurrences(of: "1", with: "3") == three, "\(language) has a form for one")
        }
    }

    /// A percentage is written where and how the language writes it, not as a number with a sign joined in code.
    @Test func aPercentageIsWrittenAsTheLanguageWritesIt() throws {
        #expect(MeterWords.percent(45) == "45%")
        let path = try #require(Bundle.main.path(forResource: "ar", ofType: "lproj"))
        let arabic = try #require(Bundle(path: path))
        #expect(MeterWords.percent(45, in: arabic) == "\u{200F}45%")
    }

    /// Arabic has a form for each of six counts. The forms for zero, one and two say the number in words and
    /// have no digit; the others open with the number, so they lead with the right-to-left mark.
    @Test func aCountHasSixFormsInArabic() {
        let forms: [(count: Int, said: String)] = [
            (0, "لا لقطات"), (1, "لقطة واحدة"), (2, "لقطتان"),
            (3, "\u{200F}3 لقطات"), (11, "\u{200F}11 لقطة"), (100, "\u{200F}100 لقطة"),
        ]
        for (count, said) in forms {
            #expect(text("\(count) snapshots", in: "ar") == said, "\(count)")
        }
    }

    /// The words for a screen reader that did not start, each naming TalkBack
    /// and the button as the language titles it, in the languages whose wording was approved here.
    private static let didNotStartWords = [
        "en": "The screen reader didn\u{2019}t start. Try Again turns on TalkBack instead.",
        "zh-Hans": "屏幕阅读器未能启动。使用\u{201C}重试\u{201D}会改为开启TalkBack。",
        "zh-Hant": "螢幕閱讀器無法啟動。使用「再試一次」會改為開啟TalkBack。",
        "ja": "スクリーンリーダーが起動しませんでした。\u{201C}再試行\u{201D}で、代わりにTalkBackをオンにします。",
        "es": "El lector de pantalla no se inició. Reintentar activa TalkBack en su lugar.",
        "ar": "لم يبدأ قارئ الشاشة. تؤدي «إعادة المحاولة» إلى تشغيل TalkBack بدلًا منه.",
    ]

    @Test(arguments: ["en"] + LocalizationTests.languages)
    func aScreenReaderThatDidNotStartIsToldInTheLanguage(language: String) throws {
        let said = text("The screen reader didn\u{2019}t start. Try Again turns on TalkBack instead.", in: language)
        if let approved = Self.didNotStartWords[language] { #expect(said == approved) }
        #expect(said != Self.didNotStartWords["en"] || language == "en", "\(language) says it in English")
        #expect(said.contains(text("Try Again", in: language)), "\(language) does not name its button: \(said)")
        #expect(ScreenReaderWords.didntStart == Self.didNotStartWords["en"])
    }

    /// `text` without the isolate Foundation puts round each argument of a localized string where the language runs
    /// right to left, inside the isolates the language's own joining string puts round it. iOS 27 isolates an
    /// argument as first-strong (U+2068); iOS 26 as the direction of its first strong letter, right to left (U+2067)
    /// for an Arabic sentence. Both are drawn and spoken alike, so the test holds the joining and not which of the
    /// two the system writes. A left-to-right isolate round an Arabic sentence would draw it differently and stays.
    private static func withoutArgumentIsolates(_ text: String) -> String {
        var plain = text
        for isolate in ["\u{2068}", "\u{2067}"] {
            plain = plain.replacingOccurrences(of: "\u{2068}" + isolate, with: "\u{2068}")
        }
        return plain.replacingOccurrences(of: "\u{2069}\u{2069}", with: "\u{2069}")
    }

    /// The failure VoiceOver is told is its title and its reason joined as the
    /// language joins sentences: Chinese and Japanese put no space between.
    @Test(arguments: ["en"] + LocalizationTests.languages)
    func theScreenReadersFailureIsJoinedAsTheLanguageJoinsSentences(language: String) throws {
        let path = try #require(Bundle.main.path(forResource: language, ofType: "lproj"), "\(language)")
        let strings = try #require(Bundle(path: path), "\(language)")
        let reason =
            Self.didNotStartWords[language]
            ?? text("The screen reader didn\u{2019}t start. Try Again turns on TalkBack instead.", in: language)
        let space = ["ja", "zh-Hans", "zh-Hant"].contains(language) ? "" : " "
        let titles: [(Bool, String)] = [
            (true, "Android\u{2019}s screen reader didn\u{2019}t turn on."),
            (false, "Android\u{2019}s screen reader didn\u{2019}t turn off."),
        ]
        for (on, title) in titles {
            let said = ScreenReaderWords.changeFailure(turningOn: on, reason: reason, in: strings)
            let sentence = text(String.LocalizationValue(title), in: language)
            // Arabic isolates each sentence from the other and opens the line with the right-to-left mark.
            let joined =
                language == "ar"
                ? "\u{200F}\u{2068}\(sentence)\u{2069} \u{2068}\(reason)\u{2069}" : sentence + space + reason
            #expect(Self.withoutArgumentIsolates(said) == joined, "\(language)")
        }
    }

    /// The notes that every language writes as English does: a term, a product
    /// name and a unit. `Localization/english-only.json` lists them as identical
    /// (the check of `scripts/localization.py` refuses any other that is).
    private static let notesEveryLanguageKeeps: Set<String> = ["AOT", "JIT", "120 Hz", "Apple Pencil"]
    /// The notes that a single language writes as English does.
    private static let notesALanguageKeeps: [String: Set<String>] = [
        "de": ["Snapshots", "VoiceOver"], "es": ["VoiceOver"], "fr": ["VoiceOver"], "ja": ["VoiceOver"],
        "ko": ["VoiceOver"], "pl": ["VoiceOver"], "pt-BR": ["Snapshots", "VoiceOver"], "ru": ["VoiceOver"],
        "tr": ["VoiceOver"], "uk": ["VoiceOver"], "vi": ["Camera", "VoiceOver"],
    ]

    /// A note in `language`, from the table of its file: `WhatsNew`, or `WhatsNewBackground` and
    /// `WhatsNewJIT` for the notes about the background modes and the JIT (a build without those leaves
    /// their tables out).
    private func noteWords(_ note: String, in language: String) -> String {
        for table in ["WhatsNew", "WhatsNewBackground", "WhatsNewJIT"] {
            let words = text(String.LocalizationValue(note), table: table, in: language)
            if words != note { return words }
        }
        return note
    }

    @Test(arguments: LocalizationTests.languages)
    func everyNoteOfTheReleasesIsTranslated(language: String) throws {
        // The notes of this build, which bundles the JIT's, and those of a build without them, whose entries
        // the JIT's can take the place of.
        let url = try #require(Bundle.main.url(forResource: "WhatsNew", withExtension: "json"))
        let releases = try WhatsNewCatalog.load() + WhatsNewCatalog.decode(Data(contentsOf: url))
        let notes = releases.flatMap(\.entries).flatMap { entry in
            [entry.title] + [entry.text].compactMap { $0 } + entry.points
        }
        try #require(!notes.isEmpty)
        for note in notes {
            let translated = noteWords(note, in: language)
            let kept =
                Self.notesEveryLanguageKeeps.contains(note)
                || Self.notesALanguageKeeps[language]?.contains(note) == true
            if kept {
                // A language may hold a number and its Latin unit, or a name's two words, together with a no-break
                // space, which is the English's note otherwise.
                let shown = translated.replacingOccurrences(of: "\u{00A0}", with: " ")
                #expect(shown == note, "\(language) shows \"\(translated)\" for \"\(note)\"")
            } else {
                #expect(translated != note, "\(language) shows \"\(note)\" in English")
            }
        }
        // The terms are notes of the releases, so a list that outlives them is found.
        let listed = Self.notesALanguageKeeps.values.reduce(into: Self.notesEveryLanguageKeeps) { $0.formUnion($1) }
        #expect(listed.isSubset(of: Set(notes)))
    }

    /// What is wrong with the permission texts of an Info.plist and one language's `InfoPlist.strings`: every
    /// usage-description key reads differently in the language, and none of them is Bluetooth's, which no build carries.
    static func permissionProblems(
        info: [String: Any], strings: [String: String], language: String
    ) -> [String] {
        var problems: [String] = []
        let keys = info.keys.filter { $0.hasPrefix("NS") && $0.hasSuffix("UsageDescription") }.sorted()
        for key in Set(info.keys).union(strings.keys) where key.hasPrefix("NSBluetooth") {
            problems.append("a build that carries no radio has \(key)")
        }
        if keys.isEmpty { problems.append("no permission text") }
        for key in keys {
            guard let english = info[key] as? String else {
                problems.append("\(key) is no text")
                continue
            }
            guard let value = strings[key] else {
                problems.append("\(language) has no \(key)")
                continue
            }
            if value.isEmpty || value == english { problems.append("\(language) shows \(key) in English") }
        }
        return problems
    }

    /// Each permission text of the Info.plist reads differently in each
    /// language: the Info.plist's own value is the English text, and the
    /// language's `InfoPlist.strings` must hold another.
    @MainActor @Test(arguments: LocalizationTests.languages)
    func thePermissionTextsAreTranslated(language: String) throws {
        let path = try #require(Bundle.main.path(
            forResource: "InfoPlist", ofType: "strings", inDirectory: nil, forLocalization: language))
        let strings = try #require(NSDictionary(contentsOfFile: path) as? [String: String])
        let info = try #require(Bundle.main.infoDictionary)
        #expect(Self.permissionProblems(info: info, strings: strings, language: language) == [])
    }

    /// No build carries a Bluetooth usage key, in the Info.plist or in a language's strings, and every key needs its
    /// translation.
    @Test func aBluetoothKeyIsRefusedAndEveryKeyNeedsItsTranslation() {
        let camera = "NSCameraUsageDescription"
        let translated = [camera: "Kamera", "NSMicrophoneUsageDescription": "Mikrofon"]
        let plain: [String: Any] = [camera: "Camera", "NSMicrophoneUsageDescription": "Microphone"]
        let withRadio = plain.merging(["NSBluetoothAlwaysUsageDescription": "Text"]) { $1 }
        #expect(Self.permissionProblems(info: plain, strings: translated, language: "de").isEmpty)
        #expect(!Self.permissionProblems(info: withRadio, strings: translated, language: "de").isEmpty)
        let inStrings = translated.merging(["NSBluetoothAlwaysUsageDescription": "Bluetooth"]) { $1 }
        #expect(!Self.permissionProblems(info: plain, strings: inStrings, language: "de").isEmpty)
        // A key that is not translated is found.
        let untranslated = Self.permissionProblems(info: plain, strings: [camera: "Camera"], language: "de")
        #expect(untranslated.contains { $0.contains("NSMicrophoneUsageDescription") })
    }

    /// Words the store screenshot review settled: Traditional Chinese says
    /// 影格速率 for the frame rate and 匯入 for importing, and Japanese
    /// writes a label and its figure with no colon between them (iOS sets the
    /// gap between Japanese and Latin text itself).
    @Test func theReviewedWordsAreSaid() {
        #expect(text("Frame rate", in: "zh-Hant") == "影格速率")
        #expect(text("Import", in: "zh-Hant") == "匯入")
        #expect(text("Folders and packages can\u{2019}t be imported.", in: "zh-Hant") == "無法匯入檔案夾和套件。")
        let items = "13項目", free = "7.5 GiB"
        #expect(text("\(items) \u{00B7} \(free) free", in: "ja") == "13項目 \u{00B7} 空き容量7.5 GiB")
        #expect(text("\(free) free on this \("iPhone")", in: "ja") == "このiPhoneの空き容量7.5 GiB")
        #expect(text("\(free) on this \("iPhone")", in: "ja") == "このiPhoneでの使用量7.5 GiB")
        #expect(text("From \(free)", in: "ja") == "元のサイズ7.5 GiB")
    }

    /// A number interpolated into a localized string takes the language's
    /// grouping (5,555), so a port is passed as text and shows its digits.
    @Test func aPortIsWrittenWithoutGrouping() {
        let message = AdbNetworkMessages.cannotStart(AdbError.io(EADDRINUSE))
        #expect(message.contains("5555"), "\(message)")
    }
}
