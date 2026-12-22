// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

private final class Anchor {}

/// The Set Up alerts' and Repair's words (`KeyStoreWords`) in each language,
/// looked up by language so that the result does not depend on the machine
/// the tests run on. The cells are the ones the owner approved; the Spanish ones are the reviewed
/// translation that came with the Spanish localization, and the Arabic ones are the catalog's own text, not yet
/// approved.
private enum Say {
    static let resources: URL = Bundle(for: Anchor.self).bundleURL
        .deletingLastPathComponent().appendingPathComponent("AndariumCore_AndariumCore.bundle")

    static func text(_ english: String, in language: String) -> String {
        String(localized: LocalizedStringResource(
            String.LocalizationValue(english), locale: Locale(identifier: language), bundle: .atURL(resources)))
    }
}

private struct Word: Sendable {
    let name: String
    /// What the production accessor says: it reads the language the lookup is run in
    /// (`KeyStoreWords.locale`), so a test names the language and gets the accessor's own text.
    let read: @Sendable () -> String
    let english: String
    let ja: String
    let hans: String
    let hant: String
    let es: String
    let ar: String

    init(
        _ name: String, _ code: @autoclosure @escaping @Sendable () -> String, _ english: String, ja: String,
        hans: String, hant: String, es: String, ar: String
    ) {
        self.name = name
        self.read = code
        self.english = english
        self.ja = ja
        self.hans = hans
        self.hant = hant
        self.es = es
        self.ar = ar
    }

    /// The production accessor's text with the lookup run in `language`.
    func code(in language: String) -> String {
        KeyStoreWords.$locale.withValue(Locale(identifier: language)) { read() }
    }

    func approved(in language: String) -> String {
        switch language {
        case "ja": ja
        case "zh-Hans": hans
        case "es": es
        case "ar": ar
        default: hant
        }
    }

    static func all() -> [Word] {
        [
            Word("incompleteTitle", KeyStoreWords.incompleteTitle,
                 "Virtual Machine Settings Missing",
                 ja: "仮想マシンの設定が見つかりません",
                 hans: "虚拟机设置缺失",
                 hant: "虛擬機器設定缺失",
                es: "Falta la configuración de la máquina virtual",
                ar: "إعدادات الجهاز الافتراضي مفقودة"),
            Word("incompleteBody", KeyStoreWords.incompleteBody,
                 "The virtual machine's data is here, but its settings are missing. Repair keeps the data and writes new settings.",
                 ja: "仮想マシンのデータは残っていますが、設定が見つかりません。“修復”でデータを保持したまま新しい設定を書き込みます。",
                 hans: "虚拟机的数据仍在，但缺少设置。“修复”会保留数据并写入新设置。",
                 hant: "虛擬機器的資料仍在，但缺少設定。「修復」會保留資料並寫入新設定。",
                es:
                    "Los datos de la máquina virtual están aquí, pero falta su configuración. Reparar conserva los datos y escribe una configuración nueva.",
                ar:
                    "بيانات الجهاز الافتراضي موجودة هنا، لكن إعداداته مفقودة. «إصلاح» يحتفظ بالبيانات ويكتب إعدادات جديدة."
            ),
            Word("repairButton", KeyStoreWords.repairButton,
                 "Repair",
                 ja: "修復",
                 hans: "修复",
                 hant: "修復",
                es: "Reparar",
                ar: "إصلاح"),
            Word("eraseButton", KeyStoreWords.eraseButton,
                 "Erase Virtual Machine",
                 ja: "仮想マシンを消去",
                 hans: "抹掉虚拟机",
                 hant: "清除虛擬機器",
                es: "Borrar máquina virtual",
                ar: "مسح الجهاز الافتراضي"),
            Word("notNowButton", KeyStoreWords.notNowButton,
                 "Not Now",
                 ja: "今はしない",
                 hans: "以后",
                 hant: "稍後再說",
                es: "Ahora no",
                ar: "ليس الآن"),
            Word("unreadableTitle", KeyStoreWords.unreadableTitle,
                 "Virtual Machine Folder Unreadable",
                 ja: "仮想マシンのフォルダを読み取れません",
                 hans: "无法读取虚拟机文件夹",
                 hant: "無法讀取虛擬機器檔案夾",
                es: "No se puede leer la carpeta de la máquina virtual",
                ar: "تعذرت قراءة مجلد الجهاز الافتراضي"),
            Word("unreadableBody", KeyStoreWords.unreadableBody,
                 "The virtual machine's folder can't be read right now. Nothing was changed.",
                 ja: "現在、仮想マシンのフォルダを読み取れません。何も変更されていません。",
                 hans: "目前无法读取虚拟机的文件夹。未作任何更改。",
                 hant: "目前無法讀取虛擬機器的檔案夾。未進行任何變更。",
                es: "La carpeta de la máquina virtual no se puede leer en este momento. No se cambió nada.",
                ar: "لا يمكن قراءة مجلد الجهاز الافتراضي حاليًا. لم يتم تغيير أي شيء."),
            Word("tryAgainButton", KeyStoreWords.tryAgainButton,
                 "Try Again",
                 ja: "再試行",
                 hans: "重试",
                 hant: "再試一次",
                es: "Reintentar",
                ar: "إعادة المحاولة"),
            Word("earlierVersionTitle", KeyStoreWords.earlierVersionTitle,
                 "Virtual Machine from an Earlier Version",
                 ja: "以前のバージョンの仮想マシン",
                 hans: "较早版本的虚拟机",
                 hant: "較早版本的虛擬機器",
                es: "Máquina virtual de una versión anterior",
                ar: "جهاز افتراضي من إصدار سابق"),
            Word("earlierVersionBody", KeyStoreWords.earlierVersionBody,
                 "This virtual machine was made by an earlier version and can't be started by this one. Erase it to set up a new one, or copy it off first with the Files app.",
                 ja: "この仮想マシンは以前のバージョンで作成されたため、このバージョンでは起動できません。消去して新しく設定するか、先に“ファイル”アプリで別の場所にコピーしてください。",
                 hans: "此虚拟机由较早版本创建，此版本无法启动。请将其抹掉以设置新虚拟机，或先使用“文件”App拷贝到其他位置。",
                 hant: "此虛擬機器由較早版本建立，此版本無法啟動。請將其清除以設定新虛擬機器，或先使用「檔案」App拷貝到其他位置。",
                es:
                    "Esta máquina virtual se creó con una versión anterior y esta versión no puede iniciarla. Bórrala para configurar una nueva o cópiala antes a otro lugar con la app Archivos.",
                ar:
                    "تم إنشاء هذا الجهاز الافتراضي بإصدار سابق ولا يمكن لهذا الإصدار بدؤه. يمكن مسحه لإعداد جهاز جديد، أو نسخه أولًا إلى مكان آخر عبر تطبيق «الملفات»."
            ),
            Word("repairingTitle", KeyStoreWords.repairingTitle,
                 "Repairing virtual machine",
                 ja: "仮想マシンを修復中",
                 hans: "正在修复虚拟机",
                 hant: "正在修復虛擬機器",
                es: "Reparando la máquina virtual",
                ar: "جارٍ إصلاح الجهاز الافتراضي"),
            Word("repairingDetail", KeyStoreWords.repairingDetail,
                 "Writing new settings for the virtual machine's data.",
                 ja: "仮想マシンのデータ用に新しい設定を書き込んでいます。",
                 hans: "正在为虚拟机的数据写入新设置。",
                 hant: "正在為虛擬機器的資料寫入新設定。",
                es: "Escribiendo una configuración nueva para los datos de la máquina virtual.",
                ar: "جارٍ كتابة إعدادات جديدة لبيانات الجهاز الافتراضي."),
            Word("repairFailure", KeyStoreWords.repairFailure,
                 "The virtual machine could not be repaired",
                 ja: "仮想マシンを修復できませんでした",
                 hans: "无法修复虚拟机",
                 hant: "無法修復虛擬機器",
                es: "No se pudo reparar la máquina virtual",
                ar: "تعذر إصلاح الجهاز الافتراضي"),
            Word("removalRefused", KeyStoreWords.removalRefused,
                 "A file of the virtual machine was not removed.",
                 ja: "仮想マシンのファイルが削除されませんでした。",
                 hans: "虚拟机的一个文件未被移除。",
                 hant: "虛擬機器的一個檔案未被移除。",
                es: "No se eliminó un archivo de la máquina virtual.",
                ar: "لم تتم إزالة أحد ملفات الجهاز الافتراضي."),
            Word("existingFilesUnusableBody", KeyStoreWords.existingFilesUnusableBody,
                 "The virtual machine's files can't be read as they are, so new settings were not written. Nothing was changed.",
                 ja: "仮想マシンのファイルはそのままでは読み取れないため、新しい設定は書き込まれませんでした。何も変更されていません。",
                 hans: "无法按现状读取虚拟机的文件，因此未写入新设置。未作任何更改。",
                 hant: "無法依現狀讀取虛擬機器的檔案，因此未寫入新設定。未進行任何變更。",
                es:
                    "Los archivos de la máquina virtual no se pueden leer tal como están, así que no se escribió una configuración nueva. No se cambió nada.",
                ar: "لا يمكن قراءة ملفات الجهاز الافتراضي كما هي، لذا لم تتم كتابة إعدادات جديدة. لم يتم تغيير أي شيء."),
            Word("settingsExistBody", KeyStoreWords.settingsExistBody,
                 "This virtual machine's settings are already here.",
                 ja: "この仮想マシンの設定はすでにあります。",
                 hans: "此虚拟机的设置已存在。",
                 hant: "此虛擬機器的設定已存在。",
                es: "La configuración de esta máquina virtual ya existe.",
                ar: "إعدادات هذا الجهاز الافتراضي موجودة بالفعل."),
        ]
    }
}

@Suite struct KeyStoreWordsLocalizationTests {
    @Test func sixteenWordsAreLocalized() {
        #expect(Word.all().count == 16)
        #expect(Set(Word.all().map(\.name)).count == 16)
    }

    @Test func theCodeSaysTheApprovedEnglish() {
        for word in Word.all() {
            #expect(word.code(in: "en") == word.english, "\(word.name)")
            #expect(Say.text(word.english, in: "en") == word.english, "\(word.name)")
        }
    }

    @Test(arguments: ["ja", "zh-Hans", "zh-Hant", "es", "ar"])
    func everyWordIsTheApprovedTranslation(language: String) {
        for word in Word.all() {
            let found = Say.text(word.english, in: language)
            #expect(found == word.approved(in: language), "\(word.name) in \(language)")
            #expect(found != word.english, "\(word.name) in \(language) is English")
        }
    }

    /// The accessor the screens read, run in each language: a plain English constant, or a key
    /// that is not the catalog's, shows here whatever language the machine of the test speaks.
    @Test(arguments: ["ja", "zh-Hans", "zh-Hant", "es", "ar"])
    func everyProductionAccessorSpeaksTheLanguageItIsRunIn(language: String) {
        for word in Word.all() {
            #expect(word.code(in: language) == word.approved(in: language), "\(word.name) in \(language)")
        }
    }

    /// The languages with no wording approved here read what the catalog holds as well.
    @Test(arguments: ShippedLanguages.translated)
    func everyProductionAccessorReadsTheCatalogInEveryLanguage(language: String) {
        for word in Word.all() {
            #expect(word.code(in: language) == Say.text(word.english, in: language), "\(word.name) in \(language)")
        }
    }

    /// A refusal's words are the same ones the alert's buttons and body use.
    @Test func eachRefusalNamesItsTitleAndBody() {
        let incomplete = KeyStoreWords.words(for: .incompleteStorage)
        #expect(incomplete.title == KeyStoreWords.incompleteTitle)
        #expect(incomplete.body == KeyStoreWords.incompleteBody)
        let unreadable = KeyStoreWords.words(for: .unreadableFolder)
        #expect(unreadable.title == KeyStoreWords.unreadableTitle)
        #expect(unreadable.body == KeyStoreWords.unreadableBody)
        let earlier = KeyStoreWords.words(for: .firstReleaseDisk)
        #expect(earlier.title == KeyStoreWords.earlierVersionTitle)
        #expect(earlier.body == KeyStoreWords.earlierVersionBody)
        let settings = KeyStoreWords.words(for: .unreadableSettings)
        #expect(settings.title == "Virtual machine settings can’t be read")
        #expect(
            settings.body
                == "Repair keeps your data and writes new settings, or erase the virtual machine to start over.")
        #expect(settings.title == KeyStoreWords.unreadableSettingsTitle)
        #expect(settings.body == KeyStoreWords.unreadableSettingsBody)
    }
}
