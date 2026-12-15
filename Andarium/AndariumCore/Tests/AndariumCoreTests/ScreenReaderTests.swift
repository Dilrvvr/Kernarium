// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

struct ScreenReaderTests {
    private let talkBack = ScreenReader.services[0]
    private let googleTalkBack = ScreenReader.services[1]
    private let switchAccess = "com.example.switch/.SwitchService"
    private let other = "com.example.other/.OtherService"

    private let reader = "com.example.reader/com.example.reader.ReaderService"

    /// The report a guest prints, record for record; `accessibility` follows
    /// the list unless a row says otherwise, and the guest has booted, has
    /// finished its setup and has no touch exploration.
    private func report(
        packages: [String] = [], services: String, pm: Int = 0, settings: Int = 0, ag: Int = 0, tg: Int = 0, ug: Int = 0,
        accessibility: String? = nil, touch: String = "0", setup: String = "1", boot: String = "1"
    ) -> String {
        let listed = !(services.isEmpty || services == "null")
        return (["pm=\(pm)", "sg=\(settings)", "ag=\(ag)", "tg=\(tg)", "ug=\(ug)"] + packages.map { "package:\($0)" }
            + ["services=\(services)", "accessibility=\(accessibility ?? (listed ? "1" : "0"))",
               "touch=\(touch)", "setup=\(setup)", "boot=\(boot)", "end=1"])
            .joined(separator: "\n") + "\n"
    }

    // MARK: Reading

    @Test func readsAGuestWithTalkBackOn() throws {
        let state = try #require(ScreenReader.parse(
            report(packages: ["com.android.talkback"], services: "\(switchAccess):\(talkBack)")))
        #expect(state.installedService == talkBack)
        #expect(state.enabledServices == [switchAccess, talkBack])
        #expect(state.isOn)
    }

    @Test func readsAGuestThatNeverHadAService() throws {
        let state = try #require(ScreenReader.parse(report(services: "null")))
        #expect(state.installedService == nil)
        #expect(state.enabledServices.isEmpty)
        #expect(!state.isOn && !state.isInstalled)
    }

    @Test func recognisesGooglesTalkBack() throws {
        let state = try #require(ScreenReader.parse(
            report(packages: ["com.google.android.marvin.talkback"], services: "")))
        #expect(state.installedService == googleTalkBack)
        #expect(!state.isOn)
    }

    @Test func prefersTheSystemBuildWhenBothAreInstalled() throws {
        let state = try #require(ScreenReader.parse(report(
            packages: ["com.google.android.marvin.talkback", "com.android.talkback"], services: googleTalkBack)))
        #expect(state.installedService == talkBack)
        // The Google build is on, not the one the switch drives.
        #expect(!state.isOn)
    }

    @Test func anotherPackageNamedLikeTalkBackIsNotTalkBack() throws {
        let state = try #require(ScreenReader.parse(report(packages: ["com.example.talkbackhelper"], services: "null")))
        #expect(!state.isInstalled)
    }

    @Test func aReadWhoseCommandFailedIsNotAState() {
        // The services line alone, or with any command's status not zero, is
        // what an old answer or a failing command prints; none is "off".
        #expect(ScreenReader.parse("") == nil)
        #expect(ScreenReader.parse("services=null\n") == nil)
        #expect(ScreenReader.parse(report(services: "", pm: 1)) == nil)
        #expect(ScreenReader.parse(report(services: "", settings: 255)) == nil)
        #expect(ScreenReader.parse(report(services: "", ag: 1)) == nil)
        #expect(ScreenReader.parse(report(services: "", tg: 1)) == nil)
        #expect(ScreenReader.parse(report(services: "", ug: 1)) == nil)
        #expect(ScreenReader.parse("pm=0\nsg=0\nag=0\npackage:com.android.talkback\n") == nil)
        let ok = Data(report(services: "null").utf8)
        #expect(ScreenReader.parse(ShellResult(stdout: ok, exitCode: 1)) == nil)
        #expect(ScreenReader.parse(ShellResult(stdout: ok, exitCode: nil)) == nil)
        #expect(ScreenReader.parse(ShellResult(stdout: ok, exitCode: 0)) != nil)
    }

    // MARK: The grammar

    /// Each of these is a reply that is not a report, however much of it looks
    /// like one: it is no state, so never on, off or "no screen reader".
    @Test func aReplyThatIsNotExactlyTheReportIsNotAState() {
        let good = report(packages: ["com.android.talkback"], services: switchAccess)
        #expect(ScreenReader.parse(good) != nil)
        let bad: [(String, String)] = [
            ("a failed status after a successful one", "pm=1\n" + report(services: "null")),
            ("pm repeated, the second failing", good.replacingOccurrences(of: "pm=0\n", with: "pm=0\npm=1\n")),
            ("a second services record", good.replacingOccurrences(of: "end=1", with: "services=\(talkBack)\nend=1")),
            ("services twice, the later one winning",
             good.replacingOccurrences(of: "services=", with: "services=\(talkBack)\nservices=")),
            ("an unknown record", good.replacingOccurrences(of: "end=1", with: "noise=1\nend=1")),
            ("a line after the terminator", good + "package:com.android.talkback\n"),
            ("a repeated terminator", good + "end=1\n"),
            ("no terminator", good.replacingOccurrences(of: "end=1\n", with: "")),
            ("a report cut after services=", "pm=0\nsg=0\nag=0\ntg=0\nug=0\nservices="),
            ("a report cut after services= with its line break", "pm=0\nsg=0\nag=0\ntg=0\nug=0\nservices=\n"),
            ("a report of the records before touch exploration existed",
             "pm=0\nsg=0\nag=0\nservices=null\naccessibility=0\nend=1\n"),
            ("no final line break", String(good.dropLast())),
            ("records out of their order", "sg=0\npm=0\nag=0\ntg=0\nug=0\nservices=null\naccessibility=0\ntouch=0\nsetup=1\nboot=1\nend=1\n"),
            ("touch and setup swapped",
             good.replacingOccurrences(of: "touch=0\nsetup=1\n", with: "setup=1\ntouch=0\n")),
            ("a missing touch record", good.replacingOccurrences(of: "touch=0\n", with: "")),
            ("a missing setup record", good.replacingOccurrences(of: "setup=1\n", with: "")),
            ("a missing boot record", good.replacingOccurrences(of: "boot=1\n", with: "")),
            ("a touch value that is not 0, 1 or null", report(services: "null", touch: "2")),
            ("an empty touch value", report(services: "null", touch: "")),
            ("a touch value of text", report(services: "null", touch: "yes")),
            ("a setup value that is not 0, 1 or null", report(services: "null", setup: "2")),
            ("a boot value that is not 0 or 1", report(services: "null", boot: "true")),
            ("touch repeated", good.replacingOccurrences(of: "touch=0\n", with: "touch=0\ntouch=1\n")),
            ("a missing accessibility record", good.replacingOccurrences(of: "accessibility=1\n", with: "")),
            ("an accessibility value that is not 0, 1 or null", report(services: "null", accessibility: "2")),
            ("an empty accessibility value", report(services: "null", accessibility: "")),
            ("a control character in a service", report(services: "a/.A\u{7}")),
            ("a tab in a service", report(services: "a/.A\t:b/.B")),
            ("a carriage return", good.replacingOccurrences(of: "\n", with: "\r\n")),
            ("a space in a service", report(services: "a/.A b/.B")),
            ("a letter that is not ASCII", report(services: "a/.\u{E9}")),
            ("a component with no class", report(services: "a/")),
            ("a component with no slash", report(services: "a.b.C")),
            ("a component with two slashes", report(services: "a/b/c")),
            ("an empty component in the list", report(services: "a/.A::b/.B")),
            ("a trailing colon", report(services: "a/.A:")),
            ("a package line with a path", report(packages: ["../x"], services: "null")),
            ("a package line that is empty", report(packages: [""], services: "null")),
            ("a glob where a service is", report(services: "*")),
        ]
        for (name, output) in bad {
            #expect(ScreenReader.parse(output) == nil, "\(name) read as a state")
        }
    }

    @Test func aReplyThatIsTooLongIsNotAState() {
        let many = (0..<20_000).map { "a\($0)/.A" }.joined(separator: ":")
        #expect(ScreenReader.parse(report(services: many)) == nil)
        let sixtyFive = (0..<65).map { "a\($0)/.A" }.joined(separator: ":")
        #expect(ScreenReader.parse(report(services: sixtyFive)) == nil)
        let sixtyFour = (0..<64).map { "a\($0)/.A" }.joined(separator: ":")
        #expect(ScreenReader.parse(report(services: sixtyFour))?.enabledServices.count == 64)
        let longComponent = "a/." + String(repeating: "B", count: 300)
        #expect(ScreenReader.parse(report(services: longComponent)) == nil)
        let longValue = (0..<40).map { "p\($0)/." + String(repeating: "C", count: 250) }.joined(separator: ":")
        #expect(longValue.utf8.count > 8192 && ScreenReader.parse(report(services: longValue)) == nil)
        let packages = (0..<65).map { "com.example.p\($0)" }
        #expect(ScreenReader.parse(report(packages: packages, services: "null")) == nil)
    }

    @Test func aReplyThatIsNotUtf8IsNotAState() {
        var bytes = Array(report(services: "a/.A").utf8)
        #expect(ScreenReader.parse(ShellResult(stdout: Data(bytes), exitCode: 0)) != nil)
        let at = bytes.firstIndex(of: UInt8(ascii: "A"))!
        bytes[at] = 0xFF
        #expect(ScreenReader.parse(ShellResult(stdout: Data(bytes), exitCode: 0)) == nil)
        // A lone continuation byte decodes to U+FFFD, which is not ASCII either.
        bytes[at] = 0x80
        #expect(ScreenReader.parse(ShellResult(stdout: Data(bytes), exitCode: 0)) == nil)
        #expect(ScreenReader.parse(report(services: "a/.A\u{FFFD}")) == nil)
    }

    @Test func aFramedEmptyOrNullSettingIsAnAnswer() throws {
        for value in ["", "null"] {
            let state = try #require(ScreenReader.parse(report(services: value)), "\(value)")
            #expect(state.enabledServices.isEmpty && !state.isOn && state.isConsistent)
        }
        // The setting is a framed value however it is empty; a whole reply
        // that is empty is none.
        #expect(ScreenReader.parse("") == nil)
        #expect(ScreenReader.parse("\n") == nil)
        #expect(ScreenReader.parse("null\n") == nil)
    }

    @Test func aNestedClassAndOtherNamesTheGuestUsesAreComponents() throws {
        let state = try #require(ScreenReader.parse(report(services: "com.example.x_1/com.example.A$B:com.y/.Z")))
        #expect(state.enabledServices == ["com.example.x_1/com.example.A$B", "com.y/.Z"])
    }

    // MARK: accessibility_enabled

    @Test func aListThatNamesTalkBackWhileAccessibilityIsOffIsNotOn() throws {
        let state = try #require(ScreenReader.parse(
            report(packages: ["com.android.talkback"], services: talkBack, accessibility: "0")))
        #expect(state.enabledServices == [talkBack])
        #expect(!state.isOn && !state.isConsistent)
        let listless = try #require(ScreenReader.parse(report(services: "null", accessibility: "1")))
        #expect(!listless.isOn && !listless.isConsistent)
        let agreeing = try #require(ScreenReader.parse(
            report(packages: ["com.android.talkback"], services: talkBack)))
        #expect(agreeing.isOn && agreeing.isConsistent)
        // A mock guest reads nothing: its list says it all.
        #expect(ScreenReaderState(installedService: talkBack, enabledServices: [talkBack]).isOn)
        #expect(ScreenReaderState(installedService: talkBack, enabledServices: [talkBack]).isConsistent)
    }

    // MARK: Another screen reader

    @Test func aServiceWithTouchExplorationIsAScreenReaderOn() throws {
        let state = try #require(ScreenReader.parse(
            report(packages: ["com.android.talkback"], services: reader, touch: "1")))
        #expect(state.isOn && state.otherReaderIsOn && !state.talkBackIsOn)
        #expect(state.installedService == talkBack && state.isInstalled)
        #expect(state.readerInUse(recorded: []) == [reader])
        #expect(!state.readerIsUnknown(recorded: []))
    }

    @Test func aServiceWithoutTouchExplorationIsNotOne() throws {
        // An accessibility menu binds without exploring by touch: accessibility
        // is on, and no screen reader is.
        let state = try #require(ScreenReader.parse(
            report(packages: ["com.android.talkback"], services: switchAccess, touch: "0")))
        #expect(state.accessibilitySetting == true && state.isConsistent)
        #expect(!state.isOn && !state.otherReaderIsOn)
        let never = try #require(ScreenReader.parse(report(services: reader, touch: "null")))
        #expect(!never.isOn)
    }

    @Test func touchExplorationNeedsAServiceAndAccessibilityOn() throws {
        // A last run's value with nothing listed, or with accessibility off.
        let listless = try #require(ScreenReader.parse(report(services: "null", accessibility: "1", touch: "1")))
        #expect(!listless.isOn)
        let off = try #require(ScreenReader.parse(report(services: reader, accessibility: "0", touch: "1")))
        #expect(!off.isOn)
    }

    @Test func aReadBeforeAndroidHasBootedSaysNothingOfAnotherReader() throws {
        let early = try #require(ScreenReader.parse(report(services: reader, touch: "1", boot: "0")))
        #expect(!early.bootCompleted && !early.isOn && !early.otherReaderIsOn)
        // TalkBack's own state is the list's and accessibility's, which hold.
        let talkBackState = try #require(ScreenReader.parse(report(
            packages: ["com.android.talkback"], services: talkBack, touch: "1", boot: "0")))
        #expect(talkBackState.isOn && talkBackState.talkBackIsOn)
    }

    @Test func setupIsCompleteOnlyWhenAndroidSaysSo() throws {
        let done = try #require(ScreenReader.parse(report(services: "null", setup: "1")))
        #expect(done.setupComplete)
        for value in ["0", "null"] {
            let running = try #require(ScreenReader.parse(report(services: "null", setup: value)), "\(value)")
            #expect(!running.setupComplete, "\(value)")
        }
    }

    @Test func aComponentIsMatchedWholeNotByItsClassName() throws {
        // Another package's service with TalkBack's class name is not TalkBack.
        let lookAlike = "com.example.reader/com.google.android.marvin.talkback.TalkBackService"
        let state = try #require(ScreenReader.parse(
            report(packages: ["com.android.talkback"], services: lookAlike, touch: "1")))
        #expect(!state.talkBackIsOn && state.otherReaderIsOn)
        #expect(state.readerInUse(recorded: []) == [lookAlike])
    }

    @Test func theReaderInUseIsToldFromTheOtherServices() throws {
        func state(_ services: [String], touch: Bool = true) -> ScreenReaderState {
            ScreenReaderState(installedService: talkBack, enabledServices: services, touchExploration: touch)
        }
        // Only TalkBack: it is the one, and no other reader is named.
        #expect(state([talkBack]).readerInUse(recorded: []).isEmpty)
        #expect(!state([talkBack]).readerIsUnknown(recorded: []))
        // The only other service, with none recorded.
        #expect(state([reader]).readerInUse(recorded: []) == [reader])
        // Several: the recorded one if listed, else none can be told.
        #expect(state([switchAccess, reader]).readerInUse(recorded: [reader]) == [reader])
        #expect(state([switchAccess, reader]).readerInUse(recorded: []).isEmpty)
        #expect(state([switchAccess, reader]).readerIsUnknown(recorded: []))
        #expect(state([switchAccess, reader]).readerIsUnknown(recorded: ["com.example.gone/.Gone"]))
        // A service beside TalkBack is not taken for the reader.
        #expect(state([talkBack, switchAccess]).readerInUse(recorded: []).isEmpty)
        #expect(!state([talkBack, switchAccess]).readerIsUnknown(recorded: []))
        // Nothing is on: nothing to turn off.
        #expect(state([reader], touch: false).readerInUse(recorded: []).isEmpty)
        #expect(!state([reader], touch: false).readerIsUnknown(recorded: []))
    }

    @Test func aServiceSeenNotToExploreByTouchIsNotTheReader() throws {
        func state(_ services: [String]) -> ScreenReaderState {
            ScreenReaderState(installedService: talkBack, enabledServices: services, touchExploration: true)
        }
        // The menu was learned to be no reader: the other service is.
        #expect(state([switchAccess, reader]).readerInUse(recorded: [], notReaders: [switchAccess]) == [reader])
        #expect(!state([switchAccess, reader]).readerIsUnknown(recorded: [], notReaders: [switchAccess]))
        // Unknown services of two packages stay ambiguous.
        #expect(state([switchAccess, reader]).readerInUse(recorded: [], notReaders: []).isEmpty)
        // A recorded reader is the one, whatever is known of the rest.
        #expect(state([switchAccess, reader]).readerInUse(recorded: [reader], notReaders: [switchAccess]) == [reader])
        // A service that was no reader and is the only one on, with a reader on,
        // is the reader after all.
        #expect(state([switchAccess]).readerInUse(recorded: [], notReaders: [switchAccess]) == [switchAccess])
        // Known non-readers only, of several: none can be told.
        #expect(state([switchAccess, other]).readerInUse(recorded: [], notReaders: [switchAccess, other]).isEmpty)
        // TalkBack beside them: TalkBack is the one in use.
        #expect(ScreenReaderState(installedService: talkBack, enabledServices: [talkBack, switchAccess, reader], touchExploration: true)
            .readerInUse(recorded: [], notReaders: [switchAccess]).isEmpty)
    }

    @Test func theServicesOfOnePackageAreTheReaderTogether() throws {
        let second = "com.example.reader/com.example.reader.SecondService"
        func state(_ services: [String]) -> ScreenReaderState {
            ScreenReaderState(installedService: talkBack, enabledServices: services, touchExploration: true)
        }
        #expect(state([reader, second]).readerInUse(recorded: []) == [reader, second])
        #expect(!state([reader, second]).readerIsUnknown(recorded: []))
        // With a menu known to be none beside them.
        #expect(state([switchAccess, reader, second]).readerInUse(recorded: [], notReaders: [switchAccess]) == [reader, second])
        // A recorded pair with one of them left on is that one.
        #expect(state([second]).readerInUse(recorded: [reader, second]) == [second])
        // Two packages with none known: ambiguous.
        #expect(state([reader, switchAccess, second]).readerInUse(recorded: []).isEmpty)
    }

    @Test func aReaderWhoseComponentsWereBothLearnedAsNoReaderIsTheReaderAgain() throws {
        // Both were seen once not to explore by touch (a reader that binds
        // late), and now they do: they are of one package, so they are one
        // reader, and the switch can turn them off.
        let second = "com.example.reader/com.example.reader.SecondService"
        let state = ScreenReaderState(
            installedService: talkBack, enabledServices: [reader, second], touchExploration: true)
        #expect(state.readerInUse(recorded: [], notReaders: [reader, second]) == [reader, second])
        #expect(!state.readerIsUnknown(recorded: [], notReaders: [reader, second]))
        // Learned services of two packages are still ambiguous, and so is one
        // that is learned beside a service that is not.
        let two = ScreenReaderState(
            installedService: talkBack, enabledServices: [reader, switchAccess], touchExploration: true)
        #expect(two.readerInUse(recorded: [], notReaders: [reader, switchAccess]).isEmpty)
        #expect(two.readerInUse(recorded: [], notReaders: [reader]) == [switchAccess])
    }

    // MARK: A guest's error text

    @Test func aGuestsErrorTextIsBoundedAndHasNoControls() {
        #expect(ScreenReader.failureText(Data()) == nil)
        #expect(ScreenReader.failureText(Data("  \n\t ".utf8)) == nil)
        #expect(ScreenReader.failureText(Data("Error: no service\n".utf8)) == "Error: no service")
        let hostile = "ok\u{1B}[31m red\u{7}\r\nsecond\u{202E}line\u{0}\u{200B}x"
        let cleaned = ScreenReader.failureText(Data(hostile.utf8)) ?? ""
        #expect(cleaned == "ok[31m red secondlinex")
        #expect(!cleaned.unicodeScalars.contains { $0.properties.generalCategory == .control || $0.properties.generalCategory == .format })
        let long = ScreenReader.failureText(Data(String(repeating: "word ", count: 5_000).utf8)) ?? ""
        #expect(long.count <= ScreenReader.maximumFailureText + 1)
        #expect(long.hasSuffix("\u{2026}"))
        #expect(ScreenReader.failureText(Data([0xFF, 0xFE, 0x41])) == "A")
    }

    @Test func everyCommandStartsByNamingTheForegroundUser() {
        let commands = [
            ScreenReader.stateCommand, ScreenReader.settingsCommand,
            ScreenReader.changeCommand(turningOn: true, services: [talkBack]),
            ScreenReader.changeCommand(turningOn: false, services: [talkBack]),
        ]
        for command in commands {
            #expect(command.hasPrefix("user=$(am get-current-user) || exit 1;"))
            // Every `pm list packages`, `settings` and `am start` carries its --user.
            for word in ["pm list packages", "settings", "am start"].map({ $0 + " " }) {
                let all = command.components(separatedBy: word).count - 1
                let named = command.components(separatedBy: "\(word)--user $user").count - 1
                #expect(all == named, "\(word) without --user in \(command)")
            }
        }
        #expect(ScreenReader.stateCommand.contains("pm list packages --user $user"))
        #expect(ScreenReader.settingsCommand.contains("am start --user $user"))
    }

    // MARK: The switch

    @Test func aMockGuestChangesAsTheShellWould() {
        let state = ScreenReaderState(installedService: talkBack, enabledServices: [switchAccess, talkBack])
        #expect(ScreenReader.state(afterTurningOn: false, state).enabledServices == [switchAccess])
        #expect(ScreenReader.state(afterTurningOn: true, ScreenReaderState(
            installedService: talkBack, enabledServices: [switchAccess])).enabledServices == [switchAccess, talkBack])
        // Another reader binds with touch exploration, and leaves with it.
        let on = ScreenReader.state(afterTurningOn: true, services: [reader], ScreenReaderState(
            installedService: talkBack, enabledServices: [switchAccess]))
        #expect(on.enabledServices == [switchAccess, reader] && on.otherReaderIsOn && on.isOn)
        let off = ScreenReader.state(afterTurningOn: false, services: [reader], on)
        #expect(off.enabledServices == [switchAccess] && !off.isOn)
    }
}
