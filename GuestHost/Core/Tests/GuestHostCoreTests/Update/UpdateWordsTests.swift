// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

#if os(macOS)
import Darwin
import Dispatch
#endif

@testable import GuestHostCore

private final class Anchor {}

/// The notice's words read the resource bundle the package ships. Tests
/// either name a language or launch with controlled language preferences,
/// so the results do not depend on the machine's language.
struct UpdateWordsTests {
    private static let languages = [
        "ja", "zh-Hans", "zh-Hant", "es", "ar", "pt-BR", "ru", "tr", "uk", "de", "fr", "vi", "pl", "ko",
    ]

    private static let resources: URL = Bundle(for: Anchor.self).bundleURL
        .deletingLastPathComponent().appendingPathComponent("GuestHostCore_GuestHostCore.bundle")

    private func text(_ value: String.LocalizationValue, in language: String) -> String {
        String(localized: LocalizedStringResource(
            value, locale: Locale(identifier: language), bundle: .atURL(Self.resources)))
    }

    @Test func theResourceBundleCarriesEveryLanguage() throws {
        let bundle = try #require(Bundle(url: Self.resources))
        let found = Set(bundle.localizations)
        for language in Self.languages { #expect(found.contains(language), "\(language) is not in \(found.sorted())") }
    }

    /// The sentences as English reads them, whatever the machine's language is.
    private static func inEnglish<Result>(_ read: () throws -> Result) rethrows -> Result {
        try UpdateWords.$language.withValue(Locale(identifier: "en"), operation: read)
    }

    @Test func englishIsTheKeyAndThePlainWords() {
        Self.inEnglish {
            #expect(UpdateWords.cardTitle == "Update available")
            #expect(UpdateWords.cardButton == "Get Update")
            #expect(UpdateWords.cardClose == "Later")
            #expect(UpdateWords.cardLine(app: "Andarium", label: "1.1 (16)", installed: "1.0 (15)")
                == "Andarium 1.1 (16) is out. You have 1.0 (15).")
            #expect(UpdateWords.detailTitle(app: "Andarium", version: "1.1") == "Andarium 1.1")
            #expect(UpdateWords.versionLine("1.1 (16)") == "Version 1.1 (16)")
            #expect(UpdateWords.released == "Released")
            #expect(UpdateWords.size == "Size")
            #expect(UpdateWords.requires == "Requires")
            #expect(UpdateWords.installed == "Installed")
            #expect(UpdateWords.requiresValue(UpdateOSVersion(major: 26)) == "iOS 26.0 or later")
            #expect(UpdateWords.updateWith(.altStore) == "Update with AltStore")
            #expect(UpdateWords.updateWith(.sideStore) == "Update with SideStore")
            #expect(UpdateWords.downloadAppFile == "Download App File")
            #expect(UpdateWords.openReleasePage == "Open Release Page")
            #expect(UpdateWords.sameAppleID
                == "Use the same Apple ID and app as before to keep your virtual machine.")
            #expect(UpdateWords.stepsTitle == "How to update")
            #expect(UpdateWords.steps == [
                "Download the app file.", "Install it with the same app or computer and the same Apple ID as before.",
            ])
            #expect(UpdateWords.skip == "Skip This Version")
            #expect(UpdateWords.done == "Done")
            #expect(UpdateWords.infoHeader == "Updates")
            #expect(UpdateWords.infoRow == "Update Available")
            #expect(UpdateWords.checkSwitch == "Check for Updates")
            #expect(UpdateWords.checkFootnote
                == "Checks once a day. Sends no account, identifier or usage data.")
        }
    }

    @Test func everyAppSentenceSaysVirtualMachineNeverGuest() {
        Self.inEnglish {
            #expect(UpdateWords.sameAppleID.contains("virtual machine"))
            for sentence in [UpdateWords.sameAppleID, UpdateWords.checkFootnote] + UpdateWords.steps {
                #expect(!sentence.lowercased().contains("guest"))
            }
        }
    }

    @Test func theCardTitleIsDistinctInEveryLanguage() {
        let titles = (["en"] + Self.languages).map { language in
            UpdateWords.$language.withValue(Locale(identifier: language)) { UpdateWords.cardTitle }
        }
        #expect(Set(titles).count == titles.count)
    }

    #if os(macOS)
    @Test func unoverriddenUpdateWordsFollowTheApplicationLanguage() throws {
        let probeKey = "GUESTHOST_UPDATE_WORDS_PROBE"
        var environment = ProcessInfo.processInfo.environment
        if let result = environment[probeKey] {
            let resourceURL = Bundle.main.bundleURL.appendingPathComponent(Self.resources.lastPathComponent)
            let words = try #require(Bundle(url: resourceURL))
            try #require(Bundle.main.preferredLocalizations.first == "ja")
            try #require(words.preferredLocalizations.first == "es")
            try UpdateWords.cardTitle.write(to: URL(fileURLWithPath: result), atomically: true, encoding: .utf8)
            return
        }

        // Bundle.main and the language preferences are process-wide. Relaunch
        // just this test as a Japanese/English app, allowing the package to
        // pick Spanish for itself so the two lookups cannot agree by accident.
        let files = FileManager.default
        let scratch = Self.resources.deletingLastPathComponent().appendingPathComponent(UUID().uuidString)
        try files.createDirectory(at: scratch, withIntermediateDirectories: false)
        defer { try? files.removeItem(at: scratch) }
        let app = scratch.appendingPathComponent("UpdateWordsProbe.app")
        let contents = app.appendingPathComponent("Contents")
        let executable = contents.appendingPathComponent("MacOS/UpdateWordsProbe")
        try files.createDirectory(at: executable.deletingLastPathComponent(), withIntermediateDirectories: true)
        let plist: [String: Any] = [
            "CFBundleExecutable": executable.lastPathComponent,
            "CFBundleDevelopmentRegion": "en",
            "CFBundleLocalizations": ["ja"],
            "CFBundleAllowMixedLocalizations": true,
        ]
        try PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0)
            .write(to: contents.appendingPathComponent("Info.plist"))
        try files.copyItem(at: try #require(Bundle.main.executableURL), to: executable)
        // The bundle-root candidate works with both SwiftPM resource accessors.
        try files.copyItem(at: Self.resources, to: app.appendingPathComponent(Self.resources.lastPathComponent))
        environment.removeValue(forKey: "PACKAGE_RESOURCE_BUNDLE_PATH")
        environment.removeValue(forKey: "PACKAGE_RESOURCE_BUNDLE_URL")

        let result = scratch.appendingPathComponent("title.txt")
        let probe = Process()
        probe.executableURL = executable
        var arguments: [String] = []
        // With a separate test bundle, the SwiftPM runner needs its executable path.
        if CommandLine.arguments.contains("--test-bundle-path") {
            let testBundle = try #require(Bundle(for: Anchor.self).executableURL)
            arguments += ["--test-bundle-path", testBundle.path]
        }
        probe.arguments = arguments + [
            "--testing-library", "swift-testing", "--filter",
            "^GuestHostCoreTests\\.UpdateWordsTests/unoverriddenUpdateWordsFollowTheApplicationLanguage",
            "-AppleLanguages", "(es, ja, en)",
        ]
        environment[probeKey] = result.path
        probe.environment = environment
        let finished = DispatchSemaphore(value: 0)
        probe.terminationHandler = { _ in finished.signal() }
        try probe.run()
        let completed = finished.wait(timeout: .now() + 30) == .success
        if !completed && probe.isRunning {
            kill(probe.processIdentifier, SIGKILL)
            _ = finished.wait(timeout: .now() + 5)
        }
        try #require(completed, "The update-language probe timed out")
        try #require(probe.terminationStatus == 0, "The update-language probe could not establish its fixture")
        let title = try String(contentsOf: result, encoding: .utf8)
        #expect(title == text("Update available", in: "ja"))
    }
    #endif

    @Test(arguments: ["es", "ar"])
    func updateWordsInALanguageRequireAnApplicationThatOffersIt(language: String) {
        let preferences = [language, "en"]
        let without = Bundle.preferredLocalizations(
            from: ["en", "ja", "zh-Hans", "zh-Hant"], forPreferences: preferences)
        let offering = Bundle.preferredLocalizations(from: without + [language], forPreferences: preferences)
        let withoutTitle = UpdateWords.$language.withValue(UpdateWords.applicationLocale(without)) {
            UpdateWords.cardTitle
        }
        let offeringTitle = UpdateWords.$language.withValue(UpdateWords.applicationLocale(offering)) {
            UpdateWords.cardTitle
        }
        #expect(withoutTitle == "Update available")
        #expect(offeringTitle == text("Update available", in: language))
        #expect(offeringTitle != withoutTitle)
        #expect(UpdateWords.applicationLocale([]).identifier == "en")
        #expect(UpdateWords.applicationLocale(["Base"]).identifier == "en")
    }

    @Test(arguments: UpdateWordsTests.languages)
    func aNamedLanguageIsTheOneTheWordsAreReadIn(language: String) {
        let named = UpdateWords.$language.withValue(Locale(identifier: language)) {
            (UpdateWords.cardTitle, UpdateWords.sameAppleID, UpdateWords.steps, UpdateWords.checkFootnote)
        }
        #expect(named.0 == text("Update available", in: language))
        #expect(named.1 == text("Use the same Apple ID and app as before to keep your virtual machine.", in: language))
        #expect(named.2.count == 2)
        #expect(named.3 == text("Checks once a day. Sends no account, identifier or usage data.", in: language))
    }

    @Test func theSizeIsWrittenAsEverySizeIs() {
        let version = UpdateVersion(
            version: "1.1", build: 16, released: UpdateDay(year: 2026, month: 11, day: 20), sizeBytes: 1_390_000_000,
            appFile: URL(string: "https://example.com/a.ipa")!)
        #expect(UpdateWords.sizeText(version) == "1.29 GiB")
    }

    @Test(arguments: UpdateWordsTests.languages)
    func theCardIsTranslated(language: String) {
        for word in [
            "Update available", "Get Update", "Later", "Skip This Version", "Done", "Updates", "Update Available",
            "Check for Updates", "Use the same Apple ID and app as before to keep your virtual machine.",
            "Install it with the same app or computer and the same Apple ID as before.",
            "Checks once a day. Sends no account, identifier or usage data.",
        ] as [String.LocalizationValue] {
            let english = text(word, in: "en")
            // German says "Updates", as English does.
            if language == "de" && english == "Updates" { continue }
            #expect(text(word, in: language) != english, "\(language) says \"\(english)\" in English")
        }
    }

    @Test func theCardLineKeepsItsThreeValuesInEveryLanguage() {
        let line = { (language: String) in
            self.text("\("Andarium") \("1.1 (16)") is out. You have \("1.0 (15)").", in: language)
        }
        #expect(line("en") == "Andarium 1.1 (16) is out. You have 1.0 (15).")
        #expect(line("ja") == "Andarium 1.1 (16)が公開されました。現在のバージョンは1.0 (15)です。")
        #expect(line("zh-Hans") == "Andarium 1.1 (16)已推出。你当前的版本为1.0 (15)。")
        #expect(line("zh-Hant") == "Andarium 1.1 (16)已推出。你目前的版本為1.0 (15)。")
        #expect(line("es") == "Ya está disponible Andarium 1.1 (16). Tienes la versión 1.0 (15).")
        // Arabic isolates each value, so that Latin text and digits keep their order inside a right-to-left line.
        // Foundation isolates each argument of a string it formats for such a language too, so the value stands
        // between two pairs of isolates, which read as one.
        #expect(
            isolatedOnce(line("ar"))
                == "صدر \u{2068}Andarium\u{2069} \u{2068}1.1 (16)\u{2069}. الإصدار المثبت لديك هو \u{2068}1.0 (15)\u{2069}."
        )
    }

    private func isolatedOnce(_ sentence: String) -> String {
        sentence.replacingOccurrences(of: "\u{2068}\u{2068}", with: "\u{2068}")
            .replacingOccurrences(of: "\u{2069}\u{2069}", with: "\u{2069}")
    }

    /// The text without the marks Arabic puts in a sentence (the right-to-left mark, and the isolates around each
    /// value), so that a value is found as it was given.
    private func withoutBidiMarks(_ sentence: String) -> String {
        let marks: Set<Unicode.Scalar> = ["\u{200F}", "\u{2068}", "\u{2069}"]
        return String(String.UnicodeScalarView(sentence.unicodeScalars.filter { !marks.contains($0) }))
    }

    @Test(arguments: UpdateWordsTests.languages)
    func theOtherSentencesKeepTheirValues(language: String) {
        let version = text("Version \("1.1 (16)")", in: language)
        #expect(withoutBidiMarks(version).contains("1.1 (16)"))
        let ios = text("iOS \("26.0") or later", in: language)
        // Arabic, German and French keep the name and the version on one line with a no-break space.
        let kept = ["ar", "de", "fr"].contains(language)
        #expect(withoutBidiMarks(ios).contains(kept ? "iOS\u{00A0}26.0" : "iOS 26.0"))
        let tool = text("Update with \("AltStore")", in: language)
        #expect(withoutBidiMarks(tool).contains("AltStore"))
        let footnote = text("Checks once a day. Sends no account, identifier or usage data.", in: language)
        #expect(!footnote.contains("%@"))
        // Chinese and Japanese write no space between their text and a Latin name or a number.
        for sentence in [version, ios, tool, footnote] {
            #expect(!sentence.contains(" Andarium"), "\(sentence)")
        }
    }
}
