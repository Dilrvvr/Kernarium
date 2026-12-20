// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The language a new Android starts in: the first of the system's languages
/// in iOS Settings in which Android's framework is translated, as the tag
/// Android itself stores when the person chooses it in the wizard.
///
/// The runtime passes it on the kernel command line
/// (`androidboot.kernarium.language`, `kernarium_runtime_boot.android_language`)
/// and the system image's init fills Android's empty language setting before
/// the framework starts (`android/lineage-24/README.md`, "Language"). Only a
/// guest that has not finished its first start is given one, and the guest
/// takes it only while it is not set up and has no language of its own, so a
/// set-up Android is never changed. The language is the system's, not the
/// per-app language Settings may give Andarium: that one is for Andarium's own
/// screens.
public enum GuestLanguage {
    /// The longest tag the boot request may carry: a three-letter language, a
    /// script and a region (`yue-Hant-HK`) is 11 characters.
    public static let maximumLength = 12

    /// `tag` when it has the form the boot request carries, or nil: a language
    /// of two or three lowercase letters, then optionally a script of four
    /// letters (the first in capitals) and a region of two capital letters or
    /// three digits, joined by hyphens (`en-US`, `zh-Hans-CN`, `es-419`).
    /// Anything else, a space or a quotation mark above all, could not be told
    /// apart from another kernel argument, so the runtime and the guest refuse
    /// it as well (`KernariumGuestLanguage.hpp`).
    public static func bootTag(_ tag: String) -> String? {
        let bytes = Array(tag.utf8)
        guard (2...maximumLength).contains(bytes.count) else { return nil }
        let subtags = bytes.split(separator: UInt8(ascii: "-"), omittingEmptySubsequences: false)
        guard subtags.count <= 3 else { return nil }
        var index = 0
        func take(_ matches: ([UInt8]) -> Bool) -> Bool {
            guard index < subtags.count, matches(Array(subtags[index])) else { return false }
            index += 1
            return true
        }
        let lower: (UInt8) -> Bool = { (UInt8(ascii: "a")...UInt8(ascii: "z")).contains($0) }
        let upper: (UInt8) -> Bool = { (UInt8(ascii: "A")...UInt8(ascii: "Z")).contains($0) }
        let digit: (UInt8) -> Bool = { (UInt8(ascii: "0")...UInt8(ascii: "9")).contains($0) }
        guard take({ (2...3).contains($0.count) && $0.allSatisfy(lower) }) else { return nil }
        _ = take({ $0.count == 4 && upper($0[0]) && $0.dropFirst().allSatisfy(lower) })
        _ = take({ ($0.count == 2 && $0.allSatisfy(upper)) || ($0.count == 3 && $0.allSatisfy(digit)) })
        return index == subtags.count ? tag : nil
    }

    /// The tag the wizard stores for the language iOS names with `languageTag`
    /// (`en`, `zh-Hans-CN`, `ja-JP`, `iw`, `es-419`, ...), or nil when the tag
    /// is not one or Android's framework has no text in that language: the language, its
    /// script and its region as Android's list has them (`en-US`, `zh-Hant-TW`,
    /// `ar-EG`), and the language alone (`ja`, `he`, `id`) when Android lists
    /// it with one region, as the wizard goes on without asking for one. A
    /// language the framework lacks (`ga`, `yue`) and a script it has no text
    /// in (`pa-Arab`, `hi-Latn`) are nil, never another script's text. A
    /// language the Setup Wizard has no text in (`fi`, `nb`) is not: the wizard
    /// shows English and Android the language.
    ///
    /// The language and its script come from the tag, the script completed
    /// from what the language usually uses (`zh-HK` is Traditional). The
    /// region is the tag's when Android lists that pair; iOS Settings has a
    /// region of its own that goes with every language (`ja-US`), and the
    /// language's usual region stands in when Android has no such pair.
    /// Spellings the platform has dropped (`iw`, `in`, `tl`, `no`) are
    /// the current ones.
    public static func androidTag(for languageTag: String) -> String? {
        guard let parts = Parts(languageTag), let keys = table.keys(of: parts.language) else { return nil }
        // The script the tag leaves out is the one its language and region usually use. Only
        // the entry for that script will do: the text of another script is not the
        // person's language, so a script Android lacks leaves the language out. A key without
        // a script is the language's usual one, so it does not serve a tag whose region
        // implies another (`kk-CN` is Arabic, and Android's `kk` is Cyrillic).
        let script = parts.script ?? likelySubtags(of: parts.identifier).script
        let scripted = script.map { "\(parts.language)-\($0)" }
        let key: String
        if let scripted, keys.contains(scripted) {
            key = scripted
        } else if keys.contains(parts.language), script == likelySubtags(of: parts.language).script {
            key = parts.language
        } else {
            return nil
        }
        guard let regions = table.regions[key] else { return nil }
        // The wizard stores the language alone where Android lists one region for it.
        if regions.count == 1 { return key }
        // Latin America's Spanish is Android's es-US, the one it has for it.
        let wanted = parts.language == "es" && parts.region == "419" ? "US" : parts.region
        let region =
            [wanted, likelySubtags(of: key).region].lazy.compactMap { $0 }.first(where: regions.contains)
            ?? regions[0]
        return "\(key)-\(region)"
    }

    /// The script and region Foundation's likely-subtags data gives an
    /// identifier (`zh-TW` is Traditional, Taiwan; `ar` is Arabic, Egypt).
    private static func likelySubtags(of identifier: String) -> (script: String?, region: String?) {
        let subtags = Locale.Language(identifier: identifier).maximalIdentifier.split(separator: "-").dropFirst()
        let script = subtags.first(where: { $0.count == 4 }).map(String.init)
        let region = subtags.first(where: { $0.count == 3 || $0.count == 2 }).map(String.init)
        return (script, region)
    }

    /// The first tag of `languageTags`, the person's languages in order of
    /// preference, that Android has a language for. The ones it lacks are
    /// skipped, and nil means none was found: the guest then starts in
    /// Android's own default.
    public static func firstAndroidTag(in languageTags: [String]) -> String? {
        for tag in languageTags {
            if let found = androidTag(for: tag) { return found }
        }
        return nil
    }

    /// The defaults domain the system's languages are read through. It is no
    /// application's own, so it holds no language an app was given in Settings,
    /// and a domain that is not the app's reads through to the global one.
    public static let systemLanguagesSuite = "AndariumGuestLanguage.SystemLanguages"

    /// The languages in iOS Settings, in order of preference: the system's
    /// list, `AppleLanguages` of the domain every application shares. An
    /// installed app cannot read that domain as a dictionary
    /// (`persistentDomain(forName:)` is empty there), and `Locale.preferredLanguages`
    /// starts with the language the person gave Andarium alone in Settings,
    /// which says nothing about the guest. Reading the key through a defaults
    /// domain of its own gives the system's list in both cases. A phone that
    /// gives no list gets `Locale.preferredLanguages`, the list the app itself
    /// sees, so the result is never empty on a phone that has a language.
    public static func systemLanguages(
        system: @autoclosure () -> Any? = UserDefaults(suiteName: systemLanguagesSuite)?
            .object(forKey: "AppleLanguages"),
        preferred: @autoclosure () -> [String] = Locale.preferredLanguages
    ) -> [String] {
        if let list = system() as? [String], !list.isEmpty { return list }
        return preferred()
    }

    /// The tag to put in the boot request of a start, or nil when the start
    /// carries none. Only a normal start of a guest whose first Android boot
    /// has not been seen to complete does: its first start, or the retry of
    /// one that ended before Android was up (`InstanceFiles.firstBootPending`,
    /// the start's kind then being `.normal`). An update, a restart, a
    /// recovery start and a safe start leave the guest's language to the
    /// guest, and so does every start after the first boot completed. The
    /// system's languages are read only for a start that carries one.
    public static func forStart(
        kind: BootKind, mode: StartMode, firstBootPending: Bool, safeBoot: Bool,
        systemLanguages: @autoclosure () -> [String] = GuestLanguage.systemLanguages()
    ) -> String? {
        guard firstBootPending, mode == .normal, !safeBoot, kind == .firstStart || kind == .normal else { return nil }
        return firstAndroidTag(in: systemLanguages()).flatMap(bootTag)
    }

    /// A language tag taken apart: the language, its script and its region in
    /// the spelling Android uses, and the tag as Foundation reads it.
    private struct Parts {
        var language: String
        var script: String?
        var region: String?

        var identifier: String {
            [language, script, region].compactMap { $0 }.joined(separator: "-")
        }

        /// Nil when `tag` is not a language tag. Keywords (`@calendar=...`),
        /// extensions (`-u-nu-latn`, `-x-private`) and variants are accepted
        /// and dropped: they do not choose a language.
        init?(_ tag: String) {
            let bytes = Array(tag.utf8)
            guard (2...64).contains(bytes.count) else { return nil }
            let withoutKeywords = bytes.prefix { $0 != UInt8(ascii: "@") }
            let subtags = withoutKeywords.split(
                omittingEmptySubsequences: false,
                whereSeparator: { $0 == UInt8(ascii: "-") || $0 == UInt8(ascii: "_") })
            let letter: (UInt8) -> Bool = { ($0 | 0x20 >= UInt8(ascii: "a")) && ($0 | 0x20 <= UInt8(ascii: "z")) }
            let digit: (UInt8) -> Bool = { (UInt8(ascii: "0")...UInt8(ascii: "9")).contains($0) }
            guard subtags.allSatisfy({ (1...8).contains($0.count) && $0.allSatisfy { letter($0) || digit($0) } }),
                let first = subtags.first, (2...3).contains(first.count), first.allSatisfy(letter)
            else { return nil }
            func text(_ subtag: ArraySlice<UInt8>) -> String { String(decoding: subtag, as: UTF8.self) }
            let legacy = ["iw": "he", "in": "id", "ji": "yi", "jw": "jv", "mo": "ro", "tl": "fil", "no": "nb"]
            let spelled = text(first).lowercased()
            language = legacy[spelled] ?? spelled
            var rest = subtags.dropFirst()
            if let next = rest.first, next.count == 4, next.allSatisfy(letter) {
                script = text(next).prefix(1).uppercased() + text(next).dropFirst().lowercased()
                rest = rest.dropFirst()
            }
            if let next = rest.first,
                (next.count == 2 && next.allSatisfy(letter)) || (next.count == 3 && next.allSatisfy(digit))
            {
                region = text(next).uppercased()
                rest = rest.dropFirst()
            }
            // What follows is a variant or an extension: it does not choose the language.
        }
    }

    /// The languages Android's framework is translated in, with the regions
    /// its language list gives each (`GuestLanguageTable.swift`, made from a
    /// release by `android/lineage-24/tools/guest_language_table.py`).
    private static let table = Table(androidLanguages)

    private struct Table {
        /// The keys of each language: the language itself, or one per script.
        private let keysByLanguage: [String: [String]]
        let regions: [String: [String]]

        func keys(of language: String) -> [String]? { keysByLanguage[language] }

        init(_ text: String) {
            var keys: [String: [String]] = [:]
            var regions: [String: [String]] = [:]
            for line in text.split(separator: "\n") {
                let columns = line.split(separator: ":")
                let key = String(columns[0])
                let language = String(key.prefix { $0 != "-" })
                keys[language, default: []].append(key)
                regions[key] = columns[1].split(separator: " ").map(String.init)
            }
            keysByLanguage = keys
            self.regions = regions
        }
    }
}
