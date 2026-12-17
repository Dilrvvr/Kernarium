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
    private static let languages = ["ja", "zh-Hans", "zh-Hant", "es", "ar"]
    /// The languages whose words the owner approved cell by cell (`bluetoothWords`, `bluetoothPermissionText`).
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
        for language in ["en"] + Self.languages {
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
    /// and the button as the language titles it.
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
        #expect(said == Self.didNotStartWords[language])
        #expect(said.contains(text("Try Again", in: language)), "\(language) does not name its button: \(said)")
        #expect(ScreenReaderWords.didntStart == Self.didNotStartWords["en"])
    }

    /// The failure VoiceOver is told is its title and its reason joined as the
    /// language joins sentences: Chinese and Japanese put no space between.
    @Test(arguments: ["en"] + LocalizationTests.languages)
    func theScreenReadersFailureIsJoinedAsTheLanguageJoinsSentences(language: String) throws {
        let path = try #require(Bundle.main.path(forResource: language, ofType: "lproj"), "\(language)")
        let strings = try #require(Bundle(path: path), "\(language)")
        let reason = try #require(Self.didNotStartWords[language])
        let space = ["ja", "zh-Hans", "zh-Hant"].contains(language) ? "" : " "
        let titles: [(Bool, String)] = [
            (true, "Android\u{2019}s screen reader didn\u{2019}t turn on."),
            (false, "Android\u{2019}s screen reader didn\u{2019}t turn off."),
        ]
        for (on, title) in titles {
            let said = ScreenReaderWords.changeFailure(turningOn: on, reason: reason, in: strings)
            let sentence = text(String.LocalizationValue(title), in: language)
            // Arabic isolates each sentence from the other and opens the line with the right-to-left mark. Foundation
            // isolates each argument of the joining string too, so a sentence stands between two pairs of isolates.
            let joined =
                language == "ar"
                ? "\u{200F}\u{2068}\(sentence)\u{2069} \u{2068}\(reason)\u{2069}" : sentence + space + reason
            let once = said.replacingOccurrences(of: "\u{2068}\u{2068}", with: "\u{2068}")
                .replacingOccurrences(of: "\u{2069}\u{2069}", with: "\u{2069}")
            #expect(once == joined, "\(language)")
        }
    }

    /// The words of the Bluetooth setting as the owner approved them, by the row of the approval table (row 1, the
    /// prompt's text, is `theBluetoothPromptTextIsTheApprovedOne`; row 13, the feedback line, is English in every
    /// language): the English text, and what each language says.
    private static let bluetoothWords: [(english: String, translations: [String: String])] = [
        // 2
        ("Bluetooth LE",
         ["ja": "Bluetooth LE",
          "zh-Hans": "低功耗蓝牙",
          "zh-Hant": "低功耗藍牙"]),
        // 3a
        ("Only Bluetooth Low Energy devices that don\u{2019}t need pairing.",
         ["ja": "ペアリング不要のBluetooth Low Energyデバイスのみ使用できます。",
          "zh-Hans": "仅支持无需配对的低功耗蓝牙设备。",
          "zh-Hant": "僅支援無需配對的低功耗藍牙裝置。"]),
        // 4
        ("Not allowed in Settings",
         ["ja": "“設定”で許可されていません",
          "zh-Hans": "未在“设置”中允许",
          "zh-Hant": "未在「設定」中允許"]),
        // 5
        ("Restricted on this device",
         ["ja": "このデバイスでは制限されています",
          "zh-Hans": "在此设备上受限",
          "zh-Hant": "在此裝置上受到限制"]),
        // 6
        ("This device has no Bluetooth to share.",
         ["ja": "このデバイスには利用可能なBluetoothがありません。",
          "zh-Hans": "此设备没有可供使用的蓝牙。",
          "zh-Hant": "此裝置沒有可供使用的藍牙。"]),
        // 7
        ("Andarium is not allowed to use Bluetooth. Turning this on offers to open Settings.",
         ["ja": "AndariumはBluetoothの使用を許可されていません。オンにすると“設定”を開くよう案内されます。",
          "zh-Hans": "Andarium未获准使用蓝牙。打开此开关会提示你前往“设置”。",
          "zh-Hant": "Andarium未獲允許使用藍牙。開啟此開關會提示你前往「設定」。"]),
        // 8
        ("Bluetooth is restricted on this device. Turning this on explains why.",
         ["ja": "このデバイスではBluetoothが制限されています。オンにすると理由が表示されます。",
          "zh-Hans": "此设备上的蓝牙受到限制。打开此开关会说明原因。",
          "zh-Hant": "此裝置上的藍牙受到限制。開啟此開關會說明原因。"]),
        // 9
        ("Allow Bluetooth access",
         ["ja": "Bluetoothへのアクセスを許可",
          "zh-Hans": "允许访问蓝牙",
          "zh-Hant": "允許取用藍牙"]),
        // 10
        ("iOS is not allowing Andarium to use Bluetooth. Turn on Bluetooth for Andarium in Settings, then come back to use it.",
         ["ja": "iOSはAndariumによるBluetoothの使用を許可していません。“設定”でAndariumの“Bluetooth”をオンにしてから、このアプリに戻って使用してください。",
          "zh-Hans": "iOS不允许Andarium使用蓝牙。请在“设置”中为Andarium打开“蓝牙”，然后返回使用。",
          "zh-Hant": "iOS不允許Andarium使用藍牙。請在「設定」中為Andarium開啟「藍牙」，然後回來使用。"]),
        // 11
        ("Bluetooth is restricted",
         ["ja": "Bluetoothが制限されています",
          "zh-Hans": "蓝牙受限",
          "zh-Hant": "藍牙受到限制"]),
        // 12
        ("This device\u{2019}s settings, such as Screen Time or a profile, do not let apps use Bluetooth, so Andarium cannot share it.",
         ["ja": "このデバイスの設定（“スクリーンタイム”やプロファイルなど）でアプリによるBluetoothの使用が許可されていないため、AndariumはBluetoothを共有できません。",
          "zh-Hans": "此设备的设置（例如“屏幕使用时间”或描述文件）不允许App使用蓝牙，因此Andarium无法共享蓝牙。",
          "zh-Hant": "此裝置的設定（例如「螢幕使用時間」或描述檔）不允許App使用藍牙，因此Andarium無法分享藍牙。"]),
    ]

    @Test(arguments: LocalizationTests.approvedLanguages)
    func theBluetoothWordsAreTheApprovedOnes(language: String) {
        for (english, translations) in Self.bluetoothWords {
            #expect(text(String.LocalizationValue(english), in: "en") == english)
            #expect(text(String.LocalizationValue(english), in: language) == translations[language], "\(language): \(english)")
        }
    }

    /// Spanish and Arabic have no approved cells yet: each of the words reads in the language. The name of the
    /// row is the one every language but Chinese keeps.
    @Test(arguments: ["es", "ar"])
    func theBluetoothWordsAreSaidInTheLanguagesWithoutApprovedCells(language: String) {
        for (english, _) in Self.bluetoothWords where english != "Bluetooth LE" {
            let said = text(String.LocalizationValue(english), in: language)
            #expect(!said.isEmpty && said != english, "\(language) says it in English: \(english)")
        }
        #expect(text("Bluetooth LE", in: language) == "Bluetooth LE")
    }

    /// What the app says for each state is among the approved texts, so the table is the one that shows.
    @MainActor @Test func theWordsTheRowSaysAreThoseOfTheApprovedTable() {
        let approved = Set(Self.bluetoothWords.map(\.english))
        let said: [String] = [
            BluetoothWords.title, BluetoothWords.note, BluetoothWords.denied, BluetoothWords.restricted,
            BluetoothWords.unavailable,
        ]
        let accesses: [BluetoothAccess] = [.unavailable, .notDetermined, .restricted, .denied, .allowed]
        let alerts = accesses.compactMap(BluetoothWords.alert(for:)).flatMap { [$0.title, $0.message] }
        let hints = accesses.map(BluetoothWords.hint(for:)).filter { !$0.isEmpty }
        for word in said + alerts + hints { #expect(approved.contains(word), "\"\(word)\" is not an approved text") }
        #expect(Set(said + alerts + hints) == approved)
    }

    /// The notes that every language writes as English does: a term, a product
    /// name and a unit. `Localization/english-only.json` lists them as identical
    /// (the check of `scripts/localization.py` refuses any other that is).
    private static let notesEveryLanguageKeeps: Set<String> = ["AOT", "JIT", "120 Hz", "Apple Pencil"]
    /// The notes that only Japanese writes as English does: none in the notes
    /// shipped now.
    private static let notesJapaneseKeeps: Set<String> = []

    /// A note in `language`, from the table of its file: `WhatsNew`, or `WhatsNewJIT` for the notes
    /// about the JIT (a build without the JIT leaves that table out).
    private func noteWords(_ note: String, in language: String) -> String {
        for table in ["WhatsNew", "WhatsNewJIT"] {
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
            let kept = Self.notesEveryLanguageKeeps.contains(note)
                || (language == "ja" && Self.notesJapaneseKeeps.contains(note))
            if kept {
                // Arabic holds a number and its Latin unit together with a no-break space, which is the English's
                // note otherwise.
                let shown = language == "ar" ? translated.replacingOccurrences(of: "\u{00A0}", with: " ") : translated
                #expect(shown == note, "\(language) shows \"\(translated)\" for \"\(note)\"")
            } else {
                #expect(translated != note, "\(language) shows \"\(note)\" in English")
            }
        }
        // The terms are notes of the releases, so a list that outlives them is found.
        #expect(Self.notesEveryLanguageKeeps.union(Self.notesJapaneseKeeps).isSubset(of: Set(notes)))
    }

    /// The permission key of Bluetooth, which only a build that has Bluetooth carries.
    static let bluetoothKey = "NSBluetoothAlwaysUsageDescription"

    /// The text of iOS's Bluetooth prompt, in each language: it names the row, "Bluetooth LE".
    static let bluetoothPermissionText: [String: String] = [
        "en": "Andarium uses Bluetooth only when you turn on Bluetooth LE, so that apps in the virtual machine can use it.",
        "ja": "Andariumは、“Bluetooth LE”をオンにしたときだけBluetoothを使用し、仮想マシン内のアプリが使えるようにします。",
        "zh-Hans": "只有在你开启“低功耗蓝牙”时，Andarium才会使用蓝牙，以供虚拟机中的应用使用。",
        "zh-Hant": "只有在你開啟「低功耗藍牙」時，Andarium才會使用藍牙，以供虛擬機器中的應用程式使用。",
    ]

    /// What is wrong with the permission texts of an Info.plist and one language's `InfoPlist.strings`: every
    /// usage-description key reads differently in the language, and `bluetoothKey` is there where (and only where) the
    /// radio is compiled in.
    static func permissionProblems(
        info: [String: Any], strings: [String: String], language: String, bluetoothCompiledIn: Bool
    ) -> [String] {
        var problems: [String] = []
        let keys = info.keys.filter { $0.hasPrefix("NS") && $0.hasSuffix("UsageDescription") }.sorted()
        if bluetoothCompiledIn, info[bluetoothKey] == nil {
            problems.append("a build that carries the radio has no \(bluetoothKey)")
        } else if !bluetoothCompiledIn, info[bluetoothKey] != nil {
            problems.append("a build that carries no radio has \(bluetoothKey)")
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
        #expect(
            Self.permissionProblems(
                info: info, strings: strings, language: language, bluetoothCompiledIn: BluetoothFeature.compiledIn)
                == [])
    }

    /// The text iOS's Bluetooth prompt shows is the owner's, in each language. The translations are in every
    /// build's `InfoPlist.strings`; they are read only for a key the Info.plist has, which a build without the
    /// radio does not.
    @MainActor @Test(arguments: LocalizationTests.approvedLanguages)
    func theBluetoothPromptTextIsTheApprovedOne(language: String) throws {
        let path = try #require(Bundle.main.path(
            forResource: "InfoPlist", ofType: "strings", inDirectory: nil, forLocalization: language))
        let strings = try #require(NSDictionary(contentsOfFile: path) as? [String: String])
        #expect(strings[Self.bluetoothKey] == Self.bluetoothPermissionText[language])
        if BluetoothFeature.compiledIn {
            let info = try #require(Bundle.main.infoDictionary)
            #expect(info[Self.bluetoothKey] as? String == Self.bluetoothPermissionText["en"])
        }
    }

    /// The prompt's text in Spanish and in Arabic names the row too, "Bluetooth LE", and reads in the language.
    @MainActor @Test(arguments: ["es", "ar"])
    func theBluetoothPromptTextInTheLanguagesWithoutApprovedCellsNamesTheRow(language: String) throws {
        let path = try #require(Bundle.main.path(
                forResource: "InfoPlist", ofType: "strings", inDirectory: nil, forLocalization: language))
        let strings = try #require(NSDictionary(contentsOfFile: path) as? [String: String])
        let text = try #require(strings[Self.bluetoothKey])
        #expect(text.contains("Bluetooth LE") && text != Self.bluetoothPermissionText["en"], "\(text)")
    }

    /// The Bluetooth key belongs to a build with the radio, and every key needs its translation.
    @Test func theBluetoothKeyIsThereOnlyWhereTheRadioIsCompiledIn() {
        let camera = "NSCameraUsageDescription"
        let translated = [camera: "Kamera", "NSMicrophoneUsageDescription": "Mikrofon", Self.bluetoothKey: "Bluetooth"]
        let plain: [String: Any] = [camera: "Camera", "NSMicrophoneUsageDescription": "Microphone"]
        let withRadio = plain.merging([Self.bluetoothKey: "Text"]) { $1 }
        func problems(_ info: [String: Any], compiled: Bool) -> [String] {
            Self.permissionProblems(info: info, strings: translated, language: "de", bluetoothCompiledIn: compiled)
        }
        #expect(problems(plain, compiled: false).isEmpty)
        #expect(problems(withRadio, compiled: true).isEmpty)
        #expect(!problems(withRadio, compiled: false).isEmpty)
        #expect(!problems(plain, compiled: true).isEmpty)
        // A key that is not translated is found, the Bluetooth key too.
        let untranslated = Self.permissionProblems(
            info: withRadio, strings: [camera: "Camera"], language: "de", bluetoothCompiledIn: true)
        #expect(untranslated.contains { $0.contains("NSMicrophoneUsageDescription") })
        #expect(untranslated.contains { $0.contains(Self.bluetoothKey) })
        let english = Self.permissionProblems(
            info: withRadio, strings: translated.merging([Self.bluetoothKey: "Text"]) { $1 }, language: "de",
            bluetoothCompiledIn: true)
        #expect(english.contains { $0.contains(Self.bluetoothKey) && $0.contains("English") })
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
