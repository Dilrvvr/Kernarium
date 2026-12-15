// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore
@testable import AndariumFeedbackLogic

/// The installation method of Send feedback: the tools the picker offers in
/// their order, the one line of the mail's information block that says which
/// was chosen, and the choice kept on the device. The package compiles the
/// application's own sources for this, with Send feedback's condition set.
struct SendFeedbackInstallMethodTests {
    /// The tools as the picker lists them, and as the mail names each.
    private static let offered: [(SendFeedbackInstallMethod, String)] = [
        (.altStore, "AltStore"), (.sideStore, "SideStore"), (.liveContainer, "LiveContainer"),
        (.feather, "Feather"), (.plumeImpactor, "Plume Impactor"),
        (.sideloadly, "Sideloadly"), (.xcode, "Xcode"), (.other, "Other"),
    ]

    private func information(
        _ method: SendFeedbackInstallMethod? = nil, channel: String? = nil, configuration: String = "Release"
    ) -> SendFeedbackInformation {
        SendFeedbackInformation(
            appVersion: "1.0", build: "9", configuration: configuration, installMethod: method,
            installChannel: channel, deviceModel: "iPhone18,1",
            systemVersion: "27.2", language: "en-US", virtualMachine: nil, androidRelease: "r20",
            runningSeconds: nil, freeSpaceBytes: 44_700_000_000, thermalState: "nominal")
    }

    /// A defaults database of this test's own, so nothing of the application's is read or written.
    private func defaults() -> (UserDefaults, () -> Void) {
        let name = "andarium.test.installMethod.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: name)!
        return (defaults, { defaults.removePersistentDomain(forName: name) })
    }

    // MARK: The tools

    @Test func theToolsAreOfferedInAFixedOrder() {
        #expect(SendFeedbackInstallMethod.allCases == Self.offered.map(\.0))
        #expect(SendFeedbackInstallMethod.allCases.map(\.name) == Self.offered.map(\.1))
    }

    @Test func theStoredValuesOfTheToolsNeverChange() {
        // A kept choice is read by a later release: a value that is renamed or reused would read as another tool.
        #expect(
            SendFeedbackInstallMethod.allCases.map(\.rawValue) == [
                "altStore", "sideStore", "liveContainer", "feather", "plumeImpactor", "sideloadly", "xcode",
                "other",
            ])
    }

    @Test func theNamesAreTheToolsOwnAndSayNothingInAnotherLanguage() {
        for (method, name) in Self.offered {
            #expect(method.name == name)
            #expect(name.allSatisfy { $0.isASCII }, "\(name) is the same in every interface language")
        }
    }

    // MARK: The mail's line

    @Test(arguments: Self.offered)
    func eachToolIsNamedInTheLineAfterTheAppLine(_ method: SendFeedbackInstallMethod, _ name: String) {
        let info = information(method)
        #expect(info.lines[0].hasPrefix("App: Andarium "))
        #expect(info.lines[1] == "Installed with: \(name)")
        #expect(info.text.contains("\nInstalled with: \(name)\n"))
        #expect(info.lines.filter { $0.hasPrefix("Installed with:") }.count == 1, "one line, not one per place")
    }

    @Test func nothingChosenSaysNotStatedAndTheOtherLinesStayAsTheyWere() {
        let none = information()
        #expect(none.lines[1] == "Installed with: not stated")
        let chosen = information(.sideStore)
        var without = chosen.lines
        without.remove(at: 1)
        var withoutNone = none.lines
        withoutNone.remove(at: 1)
        #expect(without == withoutNone, "only the one line differs")
    }

    @Test func theLineIsInTheMailBodyAfterTheDetailsAndTheSeparator() {
        let body = SendFeedbackMail.body(details: "It stops.", information: information(.liveContainer))
        #expect(body.hasPrefix("It stops.\n\n--\nApp: Andarium 1.0 (9), Release\nInstalled with: LiveContainer\nDevice:"))
        let empty = SendFeedbackMail.body(details: "", information: information())
        #expect(empty.contains("\nInstalled with: not stated\n"))
    }

    @Test func theLineIsNotMaskedAsAnIdentifierOrAPath() {
        // The mail's block is written as it is: the line is a name from a list, nothing that identifies the person.
        for (method, name) in Self.offered {
            let line = SendFeedbackInstallMethod.line(for: method)
            #expect(line == "Installed with: \(name)")
            #expect(SendFeedbackStartLog.masked(line) == line)
        }
    }

    // MARK: A build that states its install source

    @Test func theAltStoreSourceIsTheExactEnglishNameAndOneLineSaysItInPlaceOfAnyChoice() {
        #expect(SendFeedbackInstallChannel.altStorePAL == "AltStore PAL")
        #expect(SendFeedbackInstallChannel.altStorePAL.allSatisfy { $0.isASCII })
        // Whatever another build kept, and nothing at all, say the same.
        for chosen in [nil] + SendFeedbackInstallMethod.allCases.map(Optional.some) {
            let info = information(chosen, channel: SendFeedbackInstallChannel.altStorePAL, configuration: "AltStore")
            #expect(info.lines[0] == "App: Andarium 1.0 (9), AltStore")
            #expect(info.lines[1] == "Installed with: AltStore PAL")
            #expect(info.lines.filter { $0.hasPrefix("Installed with:") }.count == 1)
            #expect(!info.text.contains("not stated"))
        }
    }

    @Test func aBuildThatStatesNoSourceSaysTheChoiceAsBefore() {
        #expect(SendFeedbackInstallMethod.line(for: .sideStore, channel: nil) == "Installed with: SideStore")
        #expect(SendFeedbackInstallMethod.line(for: nil, channel: nil) == "Installed with: not stated")
        #expect(information(.sideStore, channel: nil).lines[1] == "Installed with: SideStore")
    }

    @Test func theStatedSourceIsInTheMailBody() {
        let body = SendFeedbackMail.body(
            details: "It stops.",
            information: information(.feather, channel: SendFeedbackInstallChannel.altStorePAL, configuration: "AltStore"))
        #expect(body.hasPrefix("It stops.\n\n--\nApp: Andarium 1.0 (9), AltStore\nInstalled with: AltStore PAL\nDevice:"))
        #expect(!body.contains("Feather"))
    }

    // MARK: Remembered on the device

    @Test func nothingIsRememberedUntilAToolIsChosen() {
        let (defaults, clean) = defaults()
        defer { clean() }
        #expect(SendFeedbackInstallPreference(defaults: defaults).method == nil)
    }

    @Test(arguments: Self.offered)
    func eachToolChosenIsOfferedAgainByTheNextReader(_ method: SendFeedbackInstallMethod, _ name: String) {
        let (defaults, clean) = defaults()
        defer { clean() }
        SendFeedbackInstallPreference(defaults: defaults).keep(method)
        #expect(SendFeedbackInstallPreference(defaults: defaults).method == method, "\(name)")
    }

    @Test func theLastChoiceWinsAndNotChosenForgetsIt() {
        let (defaults, clean) = defaults()
        defer { clean() }
        let preference = SendFeedbackInstallPreference(defaults: defaults)
        preference.keep(.altStore)
        preference.keep(.sideloadly)
        #expect(preference.method == .sideloadly)
        preference.keep(nil)
        #expect(preference.method == nil)
        #expect(defaults.object(forKey: SendFeedbackInstallPreference.key) == nil, "nothing is stored for no choice")
    }

    @Test func aStoredValueOfNoToolIsReadAsNotChosen() {
        let (defaults, clean) = defaults()
        defer { clean() }
        defaults.set("someOldTool", forKey: SendFeedbackInstallPreference.key)
        #expect(SendFeedbackInstallPreference(defaults: defaults).method == nil)
        defaults.set(7, forKey: SendFeedbackInstallPreference.key)
        #expect(SendFeedbackInstallPreference(defaults: defaults).method == nil)
    }

    @Test func aStoredTrollStoreIsReadAsNotChosen() {
        // The tool cannot install on iOS 26, the application's minimum, so its row is gone; a value an earlier build kept names no tool.
        let (defaults, clean) = defaults()
        defer { clean() }
        defaults.set("trollStore", forKey: SendFeedbackInstallPreference.key)
        #expect(SendFeedbackInstallPreference(defaults: defaults).method == nil)
        #expect(SendFeedbackInstallMethod.allCases.map(\.name).contains("TrollStore") == false)
    }

    @Test func theChoiceIsStoredUnderTheApplicationsPreferenceKeyAndNowhereElse() {
        let (defaults, clean) = defaults()
        defer { clean() }
        SendFeedbackInstallPreference(defaults: defaults).keep(.feather)
        #expect(SendFeedbackInstallPreference.key == "andarium.feedbackInstallMethod")
        let stored = defaults.dictionaryRepresentation().filter { $0.key.hasPrefix("andarium.") }
        #expect(stored.count == 1 && stored[SendFeedbackInstallPreference.key] as? String == "feather")
    }
}
