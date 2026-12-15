// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// Android's navigation while the key bar shows (`KeyBarNavigation.swift`): one shell exchange that
// switches Android to gesture navigation once for each virtual machine, keeps what it did in
// Android's own settings, and never takes anything back.

struct KeyBarNavigationTests {
    private let navbar = "com.android.internal.systemui.navbar."

    @Test func theExchangeNamesTheOverlayAndTheSettingAlone() {
        #expect(KeyBarNavigation.gestural == navbar + "gestural")
        #expect(KeyBarNavigation.command.contains("cmd overlay enable-exclusive --category \(navbar)gestural"))
        #expect(KeyBarNavigation.command.contains("settings put global \(KeyBarNavigation.setting) 1"))
        // Nothing in it takes a choice back: it never disables an overlay nor deletes the setting.
        #expect(!KeyBarNavigation.command.contains("disable"))
        #expect(!KeyBarNavigation.command.contains("delete"))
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
    /// Android as far as the exchange can see: the overlay that is enabled (nil: Android's default), the
    /// setting, and every command that changed anything, kept in files a stub shell function reads and writes.
    /// The exchange runs in `/bin/sh` with `cmd` and `settings` replaced by these functions.
    private final class Android {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent("keybar-\(UUID().uuidString)")
        var takesTheSwitch = true

        init(enabled: String? = nil, setting: String? = nil) throws {
            try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
            try write("enabled", enabled ?? "")
            try write("setting", setting ?? "")
            try write("log", "")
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
        /// The commands that changed something, in order.
        var changes: [String] { read("log").split(separator: "\n").map(String.init) }

        /// `cmd overlay list android` lists these, `[x]` on the one enabled, as Android 17 does, with
        /// an indent that some versions add.
        private var stubs: String {
            let navbar = "com.android.internal.systemui.navbar."
            let names = ["threebutton", "twobutton", "gestural", "gestural_narrow_back", "gestural_wide_back"]
            let list = names.map { name in
                "if [ \"$(cat '\(url("enabled").path)')\" = '\(navbar)\(name)' ]; then echo '  [x] \(navbar)\(name)'; "
                    + "else echo '  [ ] \(navbar)\(name)'; fi"
            }.joined(separator: "; ")
            let enable = takesTheSwitch ? "echo \"$4\" > '\(url("enabled").path)'" : ":"
            return "cmd() { case \"$2\" in list) echo android; \(list);; "
                + "enable-exclusive) echo \"cmd $*\" >> '\(url("log").path)'; \(enable);; esac; }; "
                + "settings() { case \"$1\" in get) v=$(cat '\(url("setting").path)'); echo \"${v:-null}\";; "
                + "put) echo \"settings $*\" >> '\(url("log").path)'; echo \"$4\" > '\(url("setting").path)';; esac; }"
        }

        /// Runs the exchange once, and answers what it printed.
        func exchange() throws -> String {
            let process = Process()
            process.executableURL = URL(fileURLWithPath: "/bin/sh")
            process.arguments = ["-c", "\(stubs); \(KeyBarNavigation.command)"]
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

    @Test func theFirstShowSwitchesToGesturesAndWritesTheSettingAfterwards() throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        let answer = try android.exchange()
        #expect(KeyBarNavigation.isSettled(answer), "\(answer)")
        #expect(android.enabled == navbar + "gestural")
        #expect(android.setting == "1")
        // The switch came first and the setting after it.
        #expect(android.changes == [enter, "settings put global \(KeyBarNavigation.setting) 1"])
    }

    @Test func androidsDefaultWithNoOverlayIsSwitchedToo() throws {
        let android = try Android()
        #expect(KeyBarNavigation.isSettled(try android.exchange()))
        #expect(android.enabled == navbar + "gestural")
        #expect(android.setting == "1")
    }

    @Test func withTheSettingThereNothingHappens() throws {
        let android = try Android(enabled: "\(navbar)twobutton", setting: "1")
        #expect(KeyBarNavigation.isSettled(try android.exchange()))
        #expect(android.changes.isEmpty)
        #expect(android.enabled == navbar + "twobutton")
    }

    @Test func aPersonsLaterChoiceOfButtonsIsKeptForEverAfter() throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        _ = try android.exchange()
        #expect(android.enabled == navbar + "gestural")
        // The person picks the buttons in Android's Settings, and the bar shows again, run after run.
        try android.person(chooses: "threebutton")
        for _ in 0..<3 { #expect(KeyBarNavigation.isSettled(try android.exchange())) }
        #expect(android.enabled == navbar + "threebutton")
        #expect(android.changes.count == 2, "\(android.changes)")
        // Buttons, then gestures again: still no change, and still no switch of anything back.
        try android.person(chooses: "gestural")
        _ = try android.exchange()
        #expect(android.enabled == navbar + "gestural")
        #expect(android.changes.count == 2)
    }

    @Test func gesturesTheNextShowFindsAlreadyInForceAreOnlyRecorded() throws {
        // The person had gestures, or a switch whose reply was lost had taken: either way nothing changes twice.
        let android = try Android(enabled: "\(navbar)gestural")
        #expect(KeyBarNavigation.isSettled(try android.exchange()))
        #expect(android.changes == ["settings put global \(KeyBarNavigation.setting) 1"])
        #expect(android.enabled == navbar + "gestural")
    }

    @Test func gesturesWithAnotherSensitivityCountAsGestures() throws {
        let android = try Android(enabled: "\(navbar)gestural_wide_back")
        #expect(KeyBarNavigation.isSettled(try android.exchange()))
        #expect(android.enabled == navbar + "gestural_wide_back")
        #expect(android.changes == ["settings put global \(KeyBarNavigation.setting) 1"])
    }

    @Test func aReplyThatWasLostIsMetByAskingAgainWithNothingChangedTwice() throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        // The switch and the setting both happened; the answer never got back. The host asks again.
        _ = try android.exchange()
        #expect(KeyBarNavigation.isSettled(try android.exchange()))
        #expect(android.changes.filter { $0.hasPrefix("cmd ") }.count == 1)
        #expect(android.changes.filter { $0.hasPrefix("settings ") }.count == 1)
    }

    @Test func aSwitchAndroidDoesNotTakeLeavesNoSetting() throws {
        let android = try Android(enabled: "\(navbar)threebutton")
        android.takesTheSwitch = false
        let answer = try android.exchange()
        #expect(!KeyBarNavigation.isSettled(answer), "\(answer)")
        #expect(android.setting == nil)
        #expect(android.enabled == navbar + "threebutton")
        // The next exchange tries again, and once it takes, the setting follows.
        android.takesTheSwitch = true
        #expect(KeyBarNavigation.isSettled(try android.exchange()))
        #expect(android.enabled == navbar + "gestural")
        #expect(android.setting == "1")
    }
    #endif
}
