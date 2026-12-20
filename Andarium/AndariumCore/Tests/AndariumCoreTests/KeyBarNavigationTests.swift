// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// Android's navigation while the key bar shows (`KeyBarNavigation.swift`): one shell exchange that
// switches Android to gesture navigation once for each virtual machine, records that in Android's own
// settings before it switches, acts only on answers it understood, and never takes a choice back.

struct KeyBarNavigationTests {
    private let navbar = "com.android.internal.systemui.navbar."

    @Test func theExchangeNamesTheOverlayAndTheSettingAlone() {
        #expect(KeyBarNavigation.gestural == navbar + "gestural")
        #expect(KeyBarNavigation.command.contains("cmd overlay enable-exclusive --category \(navbar)gestural"))
        #expect(KeyBarNavigation.command.contains("settings put global \(KeyBarNavigation.setting) 1"))
        // Nothing in it takes a choice back: it never disables an overlay, and what it deletes is its own value.
        #expect(!KeyBarNavigation.command.contains("disable"))
        #expect(KeyBarNavigation.command.components(separatedBy: "delete").count == 2)
        #expect(KeyBarNavigation.command.contains("settings delete global \(KeyBarNavigation.setting)"))
        #expect(!KeyBarNavigation.command.contains("threebutton"))
    }

    @Test func theAnswerSaysWhetherTheSettingStands() {
        #expect(KeyBarNavigation.isSettled("1\n"))
        #expect(KeyBarNavigation.isSettled("1"))
        #expect(KeyBarNavigation.isSettled("Warning: something\n1\n"))
        #expect(!KeyBarNavigation.isSettled("null\n"))
        #expect(!KeyBarNavigation.isSettled(""))
        #expect(!KeyBarNavigation.isSettled("1\nnull\n"))
        #expect(!KeyBarNavigation.isSettled("11\n"))
    }

    #if os(macOS)
    /// When a stand-in command fails: never, always, or on the calls with these numbers (from 1).
    private enum Fault {
        case never, always
        case calls([Int])

        /// The shell that runs `action` on the call whose number is `$n`, if it is a call that fails.
        func shell(_ action: String) -> String {
            switch self {
            case .never: ""
            case .always: "\(action); "
            case .calls(let numbers):
                "case \" \(numbers.map(String.init).joined(separator: " ")) \" in *\" $n \"*) \(action);; esac; "
            }
        }
    }

    /// What `cmd overlay list android` prints.
    private enum Listing {
        case normal
        /// Nothing, as a command that ran and found nothing to say.
        case empty
        /// Words that are not a list of overlays.
        case unknown
        /// The whole list, and then the command's failure.
        case failsAfterTheList
    }

    /// What `cmd overlay enable-exclusive` does.
    private enum Enable {
        /// Takes the overlay and succeeds.
        case takes
        /// Refuses and says so by its status.
        case refuses
        /// Succeeds and takes nothing (a switch that has not shown yet, or never will).
        case swallows
        /// Takes the overlay and the shell dies before it can say so.
        case takesThenCrashes
        /// The shell dies before the overlay is taken.
        case crashes
    }

    /// Android as far as the exchange can see: the overlay that is enabled (nil: Android's default), the
    /// setting, and every command that changed anything or tried to, kept in files that stub shell functions
    /// read and write. The exchange runs in `/bin/sh` with `cmd` and `settings` replaced by these functions,
    /// which fail as the tests say.
    private final class Android {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent("keybar-\(UUID().uuidString)")
        var enable = Enable.takes
        var listing = Listing.normal
        /// `settings get` that fails (status 1, nothing printed), and one that prints an empty line.
        var readFails = Fault.never
        var readIsEmpty = Fault.never
        /// `cmd overlay list` that fails, and `settings put` that fails without writing.
        var listFails = Fault.never
        var putFails = Fault.never

        init(enabled: String? = nil, setting: String? = nil) throws {
            try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
            try write("enabled", enabled ?? "")
            try write("setting", setting ?? "")
            try write("log", "")
            for counter in ["get", "list", "put"] { try write("n-\(counter)", "0") }
        }

        deinit { try? FileManager.default.removeItem(at: directory) }

        private func url(_ name: String) -> URL { directory.appendingPathComponent(name) }
        private func write(_ name: String, _ text: String) throws {
            try text.write(to: url(name), atomically: true, encoding: .utf8)
        }
        private func read(_ name: String) -> String {
            (try? String(contentsOf: url(name), encoding: .utf8))?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        }

        var enabled: String? { read("enabled").isEmpty ? nil : read("enabled") }
        var setting: String? { read("setting").isEmpty ? nil : read("setting") }
        /// The commands that changed something or tried to, in order.
        var changes: [String] { read("log").split(separator: "\n").map(String.init) }
        /// How many times the overlay was asked for.
        var switches: Int { changes.filter { $0.hasPrefix("cmd ") }.count }

        /// The next call's number, in `$n`.
        private func count(_ name: String) -> String {
            "n=$(($(cat '\(url("n-" + name).path)') + 1)); echo $n > '\(url("n-" + name).path)'; "
        }

        /// `cmd overlay list android` lists these, `[x]` on the one enabled, as Android 17 does, with
        /// an indent that some versions add.
        private var stubs: String {
            let navbar = "com.android.internal.systemui.navbar."
            let names = ["threebutton", "twobutton", "gestural", "gestural_narrow_back", "gestural_wide_back"]
            let listed = names.map { name in
                "if [ \"$(cat '\(url("enabled").path)')\" = '\(navbar)\(name)' ]; then echo '  [x] \(navbar)\(name)'; "
                    + "else echo '  [ ] \(navbar)\(name)'; fi"
            }.joined(separator: "; ")
            let list =
                switch listing {
                case .normal: "echo android; \(listed)"
                case .empty: ":"
                case .unknown: "echo 'Error: the overlay service is not running'"
                case .failsAfterTheList: "echo android; \(listed); return 1"
                }
            let log = "echo \"cmd $*\" >> '\(url("log").path)'; "
            let apply = "echo \"$4\" > '\(url("enabled").path)'"
            let switching =
                switch enable {
                case .takes: apply
                case .refuses: "return 1"
                case .swallows: ":"
                case .takesThenCrashes: "\(apply); kill -9 $$"
                case .crashes: "kill -9 $$"
                }
            let note = "echo \"settings $*\" >> '\(url("log").path)'; "
            return "cmd() { case \"$2\" in list) \(count("list"))\(listFails.shell("return 1"))\(list);; "
                + "enable-exclusive) \(log)\(switching);; esac; }; "
                + "settings() { case \"$1\" in get) \(count("get"))\(readFails.shell("return 1"))"
                + "\(readIsEmpty.shell("echo; return 0")) v=$(cat '\(url("setting").path)'); echo \"${v:-null}\";; "
                + "put) \(count("put"))\(note)\(putFails.shell("return 1")) echo \"$4\" > '\(url("setting").path)';; "
                + "delete) \(note): > '\(url("setting").path)';; esac; }"
        }

        /// Runs the exchange once, and answers what it printed. The shell is waited for on a dispatch
        /// thread, so that a test does not hold one of the test runner's own while the shell runs.
        func exchange() async throws -> String {
            let script = "\(stubs); \(KeyBarNavigation.command)"
            return try await withCheckedThrowingContinuation { continuation in
                DispatchQueue.global().async {
                    continuation.resume(with: Result { try Self.run(script) })
                }
            }
        }

        private static func run(_ script: String) throws -> String {
            let process = Process()
            process.executableURL = URL(fileURLWithPath: "/bin/sh")
            process.arguments = ["-c", script]
            let pipe = Pipe()
            process.standardOutput = pipe
            process.standardError = FileHandle.nullDevice
            process.standardInput = FileHandle.nullDevice
            try process.run()
            let data = pipe.fileHandleForReading.readDataToEndOfFile()
            process.waitUntilExit()
            return String(decoding: data, as: UTF8.self)
        }

        /// The person picks a navigation in Android's Settings.
        func person(chooses name: String) throws {
            try write("enabled", "com.android.internal.systemui.navbar." + name)
        }
    }

    private let enter = "cmd overlay enable-exclusive --category com.android.internal.systemui.navbar.gestural"
    private var record: String { "settings put global \(KeyBarNavigation.setting) 1" }
    private var forget: String { "settings delete global \(KeyBarNavigation.setting)" }

    // MARK: The first switch

    @Test func theFirstShowRecordsTheAttemptAndThenSwitchesToGestures() async throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        let answer = try await android.exchange()
        #expect(KeyBarNavigation.isSettled(answer), "\(answer)")
        #expect(android.enabled == navbar + "gestural")
        #expect(android.setting == "1")
        // The record came first: a crash after it can only give up the switch.
        #expect(android.changes == [record, enter])
    }

    @Test func androidsDefaultWithNoOverlayIsSwitchedToo() async throws {
        let android = try Android()
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.enabled == navbar + "gestural")
        #expect(android.setting == "1")
    }

    @Test func withTheSettingThereNothingHappens() async throws {
        let android = try Android(enabled: "\(navbar)twobutton", setting: "1")
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.changes.isEmpty)
        #expect(android.enabled == navbar + "twobutton")
    }

    @Test func aPersonsLaterChoiceOfButtonsIsKeptForEverAfter() async throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        _ = try await android.exchange()
        #expect(android.enabled == navbar + "gestural")
        // The person picks the buttons in Android's Settings, and the bar shows again, run after run.
        try android.person(chooses: "threebutton")
        for _ in 0..<3 { #expect(KeyBarNavigation.isSettled(try await android.exchange())) }
        #expect(android.enabled == navbar + "threebutton")
        #expect(android.changes == [record, enter])
        // Buttons, then gestures again: still no change, and still no switch of anything back.
        try android.person(chooses: "gestural")
        _ = try await android.exchange()
        #expect(android.enabled == navbar + "gestural")
        #expect(android.changes == [record, enter])
    }

    @Test func gesturesTheNextShowFindsAlreadyInForceAreOnlyRecorded() async throws {
        // The person had gestures: nothing is switched, and the record is all there is to write.
        let android = try Android(enabled: "\(navbar)gestural")
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.changes == [record])
        #expect(android.enabled == navbar + "gestural")
    }

    @Test func gesturesWithAnotherSensitivityCountAsGestures() async throws {
        let android = try Android(enabled: "\(navbar)gestural_wide_back")
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.enabled == navbar + "gestural_wide_back")
        #expect(android.changes == [record])
    }

    @Test func aReplyThatWasLostIsMetByAskingAgainWithNothingChangedTwice() async throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        // The switch and the record both happened; the answer never got back. The host asks again.
        _ = try await android.exchange()
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.switches == 1)
        #expect(android.changes.filter { $0.hasPrefix("settings ") } == [record])
    }

    // MARK: An answer that failed or is not understood (N1)

    @Test func aReadOfTheSettingThatFailsChangesNothing() async throws {
        // The person chose the buttons after the bar's switch; the read of the value fails as the shell
        // has no memory to run in. Not being told "1" is not being told "null": nothing is switched.
        let android = try Android(enabled: "\(navbar)threebutton", setting: "1")
        android.readFails = .always
        let answer = try await android.exchange()
        #expect(!KeyBarNavigation.isSettled(answer), "\(answer)")
        #expect(android.changes.isEmpty, "\(android.changes)")
        #expect(android.enabled == navbar + "threebutton")
        // Asked again once the read works, it is met by the record.
        android.readFails = .never
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.changes.isEmpty)
    }

    @Test func aReadOfTheSettingThatSaysNothingChangesNothing() async throws {
        let android = try Android(enabled: "\(navbar)threebutton", setting: "1")
        android.readIsEmpty = .always
        #expect(!KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.changes.isEmpty, "\(android.changes)")
        #expect(android.enabled == navbar + "threebutton")
    }

    @Test func aFirstReadThatFailsIsNotAnUnsetValue() async throws {
        // Nothing was ever recorded here, but the read that would say so did not answer.
        let android = try Android(enabled: "\(navbar)threebutton")
        android.readFails = .calls([1])
        #expect(!KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.changes.isEmpty, "\(android.changes)")
        #expect(android.enabled == navbar + "threebutton")
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.enabled == navbar + "gestural")
    }

    @Test func aListThatFailsIsNotNoGestures() async throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        android.listFails = .always
        #expect(!KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.changes.isEmpty, "\(android.changes)")
        #expect(android.enabled == navbar + "threebutton")
        // A person who has gestures is not told anything, or recorded, while the list does not answer.
        let gestures = try Android(enabled: "\(navbar)gestural")
        gestures.listFails = .always
        #expect(!KeyBarNavigation.isSettled(try await gestures.exchange()))
        #expect(gestures.changes.isEmpty)
    }

    @Test func aListThatEndsInFailureIsNotAList() async throws {
        // It named the overlays, and then the command failed: what it said is not relied on.
        let android = try Android(enabled: "\(navbar)threebutton")
        android.listing = .failsAfterTheList
        #expect(!KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.changes.isEmpty, "\(android.changes)")
        #expect(android.enabled == navbar + "threebutton")
    }

    @Test func aListThatSaysNothingOrNothingItsOwnIsNotNoGestures() async throws {
        for listing in [Listing.empty, .unknown] {
            let android = try Android(enabled: "\(navbar)threebutton")
            android.listing = listing
            #expect(!KeyBarNavigation.isSettled(try await android.exchange()))
            #expect(android.changes.isEmpty, "\(listing): \(android.changes)")
            #expect(android.enabled == navbar + "threebutton")
        }
    }

    // MARK: A switch that may or may not have happened (N2)

    @Test func aRecordThatCannotBeWrittenSwitchesNothing() async throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        android.putFails = .always
        #expect(!KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.switches == 0, "\(android.changes)")
        #expect(android.enabled == navbar + "threebutton")
        // Asked again once it can be written, it is the first switch.
        android.putFails = .never
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.enabled == navbar + "gestural")
        #expect(android.switches == 1)
    }

    @Test func aRecordThatCannotBeReadBackSwitchesNothing() async throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        // The first read says null; the read that checks the record does not answer.
        android.readFails = .calls([2])
        _ = try await android.exchange()
        #expect(android.switches == 0, "\(android.changes)")
        #expect(android.enabled == navbar + "threebutton")
        // The record may be there; whatever it is, a later choice by a person is not undone by a second try.
        try android.person(chooses: "twobutton")
        _ = try await android.exchange()
        #expect(android.switches == 0)
        #expect(android.enabled == navbar + "twobutton")
    }

    @Test func aCrashAfterTheRecordGivesUpTheSwitchRatherThanRiskItTwice() async throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        android.enable = .crashes
        _ = try await android.exchange()
        #expect(android.setting == "1")
        #expect(android.enabled == navbar + "threebutton")
        // The person picks a navigation, and the bar shows in the next run: nothing is switched over it.
        android.enable = .takes
        try android.person(chooses: "threebutton")
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.enabled == navbar + "threebutton")
        #expect(android.switches == 1, "\(android.changes)")
    }

    @Test func aSwitchWhoseReplyWasLostIsNotMadeAgainOverAPersonsLaterChoice() async throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        android.enable = .takesThenCrashes
        _ = try await android.exchange()
        #expect(android.enabled == navbar + "gestural")
        try android.person(chooses: "threebutton")
        android.enable = .takes
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.enabled == navbar + "threebutton")
        #expect(android.switches == 1, "\(android.changes)")
    }

    @Test func aSwitchThatCannotBeVerifiedIsNotMadeAgainOverAPersonsLaterChoice() async throws {
        // The overlay went in; the list that would show it does not answer; the person then picks buttons.
        let android = try Android(enabled: "\(navbar)threebutton")
        android.listFails = .calls([2])
        _ = try await android.exchange()
        #expect(android.enabled == navbar + "gestural")
        try android.person(chooses: "threebutton")
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.enabled == navbar + "threebutton")
        #expect(android.switches == 1, "\(android.changes)")
    }

    @Test func aSwitchThatSucceedsAndShowsNothingIsNotMadeAgain() async throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        android.enable = .swallows
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.setting == "1")
        for _ in 0..<2 { _ = try await android.exchange() }
        #expect(android.switches == 1, "\(android.changes)")
    }

    @Test func aRefusalThatIsCertainTakesTheRecordBackAndIsTriedAgain() async throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        android.enable = .refuses
        let answer = try await android.exchange()
        #expect(!KeyBarNavigation.isSettled(answer), "\(answer)")
        #expect(android.setting == nil)
        #expect(android.enabled == navbar + "threebutton")
        #expect(android.changes == [record, enter, forget])
        // The next exchange tries again, and once Android takes it the record stays.
        android.enable = .takes
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.enabled == navbar + "gestural")
        #expect(android.setting == "1")
    }

    @Test func aRefusalThatCannotBeConfirmedKeepsTheRecord() async throws {
        // The command failed, but the list that would show gestures not in force does not answer.
        let android = try Android(enabled: "\(navbar)threebutton")
        android.enable = .refuses
        android.listFails = .calls([2])
        #expect(KeyBarNavigation.isSettled(try await android.exchange()))
        #expect(android.setting == "1")
        #expect(!android.changes.contains(forget), "\(android.changes)")
        android.enable = .takes
        _ = try await android.exchange()
        #expect(android.switches == 1)
    }
    #endif
}
