// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The commands run in a real shell against stand-ins for `am`, `pm`,
/// `getprop`, `sleep` and `settings` that keep the setting in a file, so what
/// each command does to the list, and what it prints, is what is checked. The
/// stand-in `sleep` waits for nothing and runs `after-sleep` when there is one,
/// which is how a setting moves during the second a read waits.
struct ScreenReaderShellTests {
    private let talkBack = ScreenReader.services[0]
    private let googleTalkBack = ScreenReader.services[1]
    private let switchAccess = "com.example.switch/.SwitchService"
    private let other = "com.example.other/.OtherService"
    private let reader = "com.example.reader/com.example.reader.ReaderService"
    private let second = "com.example.reader/com.example.reader.SecondService"
    /// The packages of the guests that have the other readers installed.
    private let installed = ["com.android.talkback", "com.example.reader", "com.example.other", "com.example.switch"]

    /// A guest's tools in a temporary directory.
    final class FakeAndroid {
        let directory: URL
        /// The foreground user's number: each user has a store of its own.
        let user: String

        init(packages: [String] = ["com.android.talkback"], user: String = "0") throws {
            self.user = user
            directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
            try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
            try write("packages", packages.map { "package:\($0)" }.joined(separator: "\n"))
            try write("user", user)
            try tool("am", """
                case "$1" in
                get-current-user) cat "$FAKE/user"; [ -e "$FAKE/fail-user" ] && exit 7; exit 0 ;;
                start) echo "am $*" >>"$FAKE/log"; [ -e "$FAKE/fail-start" ] && exit 1; exit 0 ;;
                esac
                """)
            try write("boot", "1")
            try tool("getprop", """
                [ "$1" = sys.boot_completed ] && cat "$FAKE/boot"
                exit 0
                """)
            try tool("sleep", """
                echo "sleep $*" >>"$FAKE/sleeps"
                [ -e "$FAKE/after-sleep" ] && sh "$FAKE/after-sleep"
                exit 0
                """)
            try tool("pm", """
                echo "pm $*" >>"$FAKE/log"
                [ -e "$FAKE/fail-pm" ] && exit 1
                if [ "$1" = path ]; then
                    for p; do :; done
                    grep -qx "package:$p" "$FAKE/packages" || exit 1
                    echo "package:/data/app/$p/base.apk"; exit 0
                fi
                cat "$FAKE/packages"
                """)
            try tool("settings", """
                echo "settings $*" >>"$FAKE/log"
                u=0
                [ "$1" = --user ] && { u=$2; shift 2; }
                action=$1; key=$3
                store="$FAKE/u$u"; mkdir -p "$store"
                case "$action" in
                get) [ -e "$FAKE/fail-get" ] && exit 1
                     [ -e "$FAKE/fail-get-$key" ] && exit 1
                     if [ -e "$FAKE/fail-get-after-write" ] && grep -q -e ' put ' -e ' delete ' "$FAKE/log"; then exit 1; fi
                     if [ -e "$store/$key" ]; then cat "$store/$key"; else echo null; fi ;;
                put) [ -e "$FAKE/fail-put-$key" ] && exit 1; printf '%s' "$4" >"$store/$key" ;;
                delete) [ -e "$FAKE/fail-delete" ] && exit 1; rm -f "$store/$key"; exit 0 ;;
                esac
                """)
        }

        deinit { try? FileManager.default.removeItem(at: directory) }

        func write(_ name: String, _ text: String) throws {
            try text.write(to: directory.appendingPathComponent(name), atomically: true, encoding: .utf8)
        }

        func tool(_ name: String, _ body: String) throws {
            let url = directory.appendingPathComponent(name)
            try ("#!/bin/sh\n" + body + "\n").write(to: url, atomically: true, encoding: .utf8)
            try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: url.path)
        }

        /// The list `user` has, as Android's own page left it (the foreground
        /// user's unless another is named).
        func set(services: [String]?, enabled: Bool? = nil, user named: String? = nil) throws {
            let store = directory.appendingPathComponent("u\(named ?? user)")
            try FileManager.default.createDirectory(at: store, withIntermediateDirectories: true)
            let key = store.appendingPathComponent("enabled_accessibility_services")
            if let services { try services.joined(separator: ":").write(to: key, atomically: true, encoding: .utf8) }
            else { try? FileManager.default.removeItem(at: key) }
            // Android keeps `accessibility_enabled` on while a service is listed.
            let on = enabled ?? (services.map { !$0.isEmpty } ?? false)
            try (on ? "1" : "0").write(
                to: store.appendingPathComponent("accessibility_enabled"), atomically: true, encoding: .utf8)
        }

        /// A list that is not one, written as it is.
        func setRaw(services: String, user named: String? = nil) throws {
            let store = directory.appendingPathComponent("u\(named ?? user)")
            try FileManager.default.createDirectory(at: store, withIntermediateDirectories: true)
            try services.write(to: store.appendingPathComponent("enabled_accessibility_services"), atomically: true, encoding: .utf8)
        }

        func fail(_ name: String) throws { try write(name, "") }

        /// What Android keeps of a setting other than the list, for the
        /// foreground user.
        func put(_ key: String, _ value: String) throws {
            let store = directory.appendingPathComponent("u\(user)")
            try FileManager.default.createDirectory(at: store, withIntermediateDirectories: true)
            try value.write(to: store.appendingPathComponent(key), atomically: true, encoding: .utf8)
        }

        /// How many times the commands waited.
        var sleeps: [String] { (read("sleeps") ?? "").split(separator: "\n").map(String.init) }

        func services(of named: String? = nil) -> String? { read("u\(named ?? user)/enabled_accessibility_services") }
        func accessibilityEnabled(of named: String? = nil) -> String? { read("u\(named ?? user)/accessibility_enabled") }
        var services: String? { services() }
        var accessibilityEnabled: String? { accessibilityEnabled() }
        /// Whether a command wrote or deleted anything.
        var wrote: Bool { log.contains { $0.contains(" put ") || $0.contains(" delete ") } }
        var log: [String] { (read("log") ?? "").split(separator: "\n").map(String.init) }
        /// The package manager's questions about a reader's package: the report's
        /// own, about TalkBack, is not one.
        var packageChecks: [String] {
            log.filter { $0.hasPrefix("pm list packages") && !$0.hasSuffix(" talkback") }
        }

        private func read(_ name: String) -> String? {
            try? String(contentsOf: directory.appendingPathComponent(name), encoding: .utf8)
        }

        func run(_ command: String) throws -> ShellResult {
            let process = Process()
            process.executableURL = URL(fileURLWithPath: "/bin/sh")
            process.arguments = ["-c", command]
            // Where a pattern in a value could find files to name.
            process.currentDirectoryURL = directory
            process.environment = ["PATH": "\(directory.path):/usr/bin:/bin", "FAKE": directory.path]
            let output = Pipe()
            process.standardOutput = output
            let errors = Pipe()
            process.standardError = errors
            try process.run()
            let data = output.fileHandleForReading.readDataToEndOfFile()
            process.waitUntilExit()
            return ShellResult(stdout: data, exitCode: Int(process.terminationStatus))
        }
    }

    // MARK: Reading

    @Test func aReadReportsTheGuestsState() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [switchAccess, talkBack])
        let state = try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand)))
        #expect(state.isOn && state.enabledServices == [switchAccess, talkBack])
        #expect(guest.log.allSatisfy { $0.contains("--user 0") })
    }

    @Test func eachFailingCommandMakesTheReadFail() throws {
        for failing in ["fail-pm", "fail-get"] {
            let guest = try FakeAndroid()
            try guest.fail(failing)
            let result = try guest.run(ScreenReader.stateCommand)
            // The shell's own status is zero: the markers carry the failure.
            #expect(result.exitCode == 0)
            #expect(ScreenReader.parse(result) == nil, "\(failing) read as a state")
        }
        let none = try FakeAndroid()
        try none.write("user", "")
        #expect(try none.run(ScreenReader.stateCommand).exitCode != 0)
    }

    @Test func theForegroundUserIsTheOneNamed() throws {
        let guest = try FakeAndroid(user: "10")
        _ = try guest.run(ScreenReader.stateCommand)
        _ = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
        _ = try guest.run(ScreenReader.settingsCommand)
        #expect(!guest.log.isEmpty && guest.log.allSatisfy { $0.contains("--user 10") })
    }

    // MARK: Touch exploration, boot and setup

    @Test func aReadReportsWhetherAServiceExploresByTouch() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [reader])
        try guest.put("touch_exploration_enabled", "1")
        let state = try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand)))
        #expect(state.touchExploration && state.otherReaderIsOn && state.isOn && state.talkBackIsOn == false)
        #expect(state.readerInUse(recorded: []) == [reader])

        // A service that does not explore by touch is not a screen reader.
        try guest.put("touch_exploration_enabled", "0")
        let menu = try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand)))
        #expect(!menu.touchExploration && !menu.isOn && menu.enabledServices == [reader])
        // Never written reads as off.
        let fresh = try FakeAndroid()
        let none = try #require(ScreenReader.parse(try fresh.run(ScreenReader.stateCommand)))
        #expect(!none.touchExploration && !none.isOn)
    }

    @Test func onceBootedAReadWaitsASecondAndTheLaterReadingCounts() throws {
        // A reader that restarts as Android unlocks reads as off, then as on:
        // the first reading is the last one before it binds.
        let guest = try FakeAndroid()
        try guest.set(services: [reader], enabled: false)
        try guest.put("touch_exploration_enabled", "0")
        try guest.write("after-sleep", """
            printf 1 >"$FAKE/u0/accessibility_enabled"; printf 1 >"$FAKE/u0/touch_exploration_enabled"
            """)
        let state = try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand)))
        #expect(guest.sleeps == ["sleep 1"])
        #expect(state.isOn && state.otherReaderIsOn && state.bootCompleted)
        let reads = guest.log.filter { $0.hasSuffix("get secure touch_exploration_enabled") }
        #expect(reads.count == 2)
    }

    @Test func aListOfTalkBackAloneOrOfNothingIsReadOnce() throws {
        for services in [[], [talkBack], [ScreenReader.services[1]]] {
            let guest = try FakeAndroid()
            try guest.set(services: services)
            try guest.put("touch_exploration_enabled", "1")
            let state = try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand)), "\(services)")
            #expect(guest.sleeps.isEmpty, "\(services)")
            // The guest has the first build, so only it is the one on.
            #expect(state.bootCompleted && state.isOn == (services == [talkBack]), "\(services)")
            #expect(guest.log.filter { $0.hasSuffix("get secure enabled_accessibility_services") }.count == 1)
        }
        // TalkBack beside another service is read again.
        let both = try FakeAndroid()
        try both.set(services: [talkBack, reader])
        _ = try both.run(ScreenReader.stateCommand)
        #expect(both.sleeps == ["sleep 1"])
    }

    @Test func aReadBeforeAndroidHasBootedDoesNotWaitAndSaysSo() throws {
        for booted in ["0", "", "garbage"] {
            let guest = try FakeAndroid()
            try guest.write("boot", booted)
            try guest.set(services: [reader])
            try guest.put("touch_exploration_enabled", "1")
            let state = try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand)), "\(booted)")
            #expect(guest.sleeps.isEmpty, "\(booted)")
            #expect(!state.bootCompleted && !state.isOn, "\(booted)")
        }
    }

    @Test func aChangeReportsTheReaderOnceItHasBound() throws {
        // The reader binds within half a second of the write: the report that
        // ends the command is taken a second after the first.
        let guest = try FakeAndroid(packages: installed)
        try guest.set(services: [switchAccess])
        try guest.write("after-sleep", #"printf 1 >"$FAKE/u0/touch_exploration_enabled""#)
        let state = try #require(ScreenReader.parse(try guest.run(
            ScreenReader.changeCommand(turningOn: true, services: [reader]))))
        #expect(guest.services == "\(switchAccess):\(reader)")
        #expect(state.isOn && state.otherReaderIsOn && state.isConsistent)
    }

    @Test func theSetupWizardIsRunningUntilAndroidSaysItIsDone() throws {
        let guest = try FakeAndroid()
        let fresh = try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand)))
        #expect(!fresh.setupComplete)
        try guest.put("user_setup_complete", "0")
        #expect(try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand))).setupComplete == false)
        try guest.put("user_setup_complete", "1")
        #expect(try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand))).setupComplete)
    }

    @Test func aTouchOrSetupReadThatFailsMakesTheReadFail() throws {
        for failing in ["fail-get-touch_exploration_enabled", "fail-get-user_setup_complete"] {
            let guest = try FakeAndroid()
            try guest.fail(failing)
            let result = try guest.run(ScreenReader.stateCommand)
            #expect(ScreenReader.parse(result) == nil, "\(failing) read as a state")
        }
    }

    // MARK: Changing

    @Test func turningOnAddsTalkBackAfterTheOtherServices() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [switchAccess])
        let state = try #require(ScreenReader.parse(try guest.run(
            ScreenReader.changeCommand(turningOn: true, services: [talkBack]))))
        #expect(guest.services == "\(switchAccess):\(talkBack)")
        #expect(guest.accessibilityEnabled == "1")
        #expect(state.isOn && state.enabledServices == [switchAccess, talkBack])
    }

    @Test func turningOnTwiceDoesNotListTalkBackTwice() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [talkBack])
        _ = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
        #expect(guest.services == talkBack)
    }

    @Test func turningOffKeepsTheOtherServicesOn() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [talkBack, switchAccess, googleTalkBack])
        let state = try #require(ScreenReader.parse(try guest.run(
            ScreenReader.changeCommand(turningOn: false, services: [talkBack]))))
        #expect(guest.services == switchAccess)
        #expect(guest.accessibilityEnabled == "1")
        #expect(!state.isOn)
    }

    @Test func turningOffTheLastServiceTurnsAccessibilityOff() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [talkBack], enabled: true)
        let state = try #require(ScreenReader.parse(try guest.run(
            ScreenReader.changeCommand(turningOn: false, services: [talkBack]))))
        #expect(guest.services == nil)
        #expect(guest.accessibilityEnabled == "0")
        #expect(state.enabledServices.isEmpty)
    }

    @Test func aServiceAndroidTurnedOnMeanwhileSurvivesBothChanges() throws {
        // The command reads the list itself, so it neither drops `other` nor
        // needs the host's list.
        let guest = try FakeAndroid()
        try guest.set(services: [talkBack, other])
        _ = try guest.run(ScreenReader.changeCommand(turningOn: false, services: [talkBack]))
        #expect(guest.services == other)
        try guest.set(services: [other, switchAccess])
        _ = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
        #expect(guest.services == "\(other):\(switchAccess):\(talkBack)")
    }

    @Test func turningAnotherReaderOffTakesOutThatServiceAndTalkBackOnly() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [switchAccess, reader, talkBack])
        _ = try guest.run(ScreenReader.changeCommand(turningOn: false, services: [reader]))
        #expect(guest.services == switchAccess)
        #expect(guest.accessibilityEnabled == "1")

        // The last service: accessibility goes off with it.
        try guest.set(services: [reader])
        let state = try #require(ScreenReader.parse(try guest.run(
            ScreenReader.changeCommand(turningOn: false, services: [reader]))))
        #expect(guest.services == nil && guest.accessibilityEnabled == "0")
        #expect(!state.isOn && state.enabledServices.isEmpty)
    }

    @Test func turningTalkBackOffLeavesAnotherReaderOn() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [reader, talkBack])
        _ = try guest.run(ScreenReader.changeCommand(turningOn: false, services: [talkBack]))
        #expect(guest.services == reader)
    }

    @Test func turningAnotherReaderOnAddsItOnceAfterTheOtherServices() throws {
        let guest = try FakeAndroid(packages: installed)
        try guest.set(services: [switchAccess])
        _ = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [reader]))
        #expect(guest.services == "\(switchAccess):\(reader)")
        _ = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [reader]))
        #expect(guest.services == "\(switchAccess):\(reader)")
        #expect(guest.accessibilityEnabled == "1")
    }

    // MARK: Another reader: its package, its services, its binding

    @Test func aReaderWhosePackageIsGoneIsNotWrittenToTheList() throws {
        // Android keeps a component of no package, where its own page cannot
        // list it to be removed.
        let guest = try FakeAndroid()
        try guest.set(services: [switchAccess])
        let result = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [reader]))
        #expect(result.exitCode == ScreenReader.notInstalledStatus)
        #expect(guest.services == switchAccess && !guest.wrote)
        #expect(ScreenReader.parse(result) == nil)
        // Every package the services name is checked, once each.
        let pair = try FakeAndroid(packages: ["com.android.talkback", "com.example.reader"])
        let both = try pair.run(ScreenReader.changeCommand(turningOn: true, services: [reader, second, other]))
        #expect(both.exitCode == ScreenReader.notInstalledStatus && !pair.wrote)
        #expect(pair.packageChecks.count == 2)
        // TalkBack's own is not asked of the package manager, and neither is a
        // change that turns services off.
        let talk = try FakeAndroid(packages: [])
        _ = try talk.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
        _ = try talk.run(ScreenReader.changeCommand(turningOn: false, services: [reader]))
        #expect(talk.packageChecks.isEmpty)
    }

    @Test func aPackageListingThatFailsIsAFailureAndNotAPackageGone() throws {
        // Only a listing that succeeded and has no line for the package says
        // it is gone: the guest's record of the reader is kept on any other
        // answer (`ScreenReaderRefusal.notInstalled`).
        let guest = try FakeAndroid(packages: installed)
        try guest.set(services: [switchAccess])
        try guest.fail("fail-pm")
        let result = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [reader]))
        #expect(result.exitCode == 1 && result.exitCode != ScreenReader.notInstalledStatus)
        #expect(guest.services == switchAccess && !guest.wrote)
        #expect(guest.packageChecks == ["pm list packages --user 0 com.example.reader"])
        // The same guest, its package manager well: the reader is turned on,
        // and a package of a name that only contains the reader's is no reader's.
        let well = try FakeAndroid(packages: ["com.android.talkback", "com.example.reader.extra"])
        try well.set(services: [switchAccess])
        #expect(try well.run(ScreenReader.changeCommand(turningOn: true, services: [reader])).exitCode
                == ScreenReader.notInstalledStatus)
        let present = try FakeAndroid(packages: installed)
        try present.set(services: [switchAccess])
        #expect(try present.run(ScreenReader.changeCommand(turningOn: true, services: [reader])).exitCode == 0)
        #expect(present.services == "\(switchAccess):\(reader)")
    }

    @Test func theServicesOfOneReaderAreTurnedOnAndOffTogether() throws {
        let guest = try FakeAndroid(packages: installed)
        try guest.set(services: [switchAccess, talkBack])
        let on = try #require(ScreenReader.parse(try guest.run(
            ScreenReader.changeCommand(turningOn: true, services: [reader, second]))))
        #expect(guest.services == "\(switchAccess):\(reader):\(second)")
        #expect(on.enabledServices == [switchAccess, reader, second])
        #expect(try guest.run(ScreenReader.changeCommand(turningOn: true, services: [reader, second])).exitCode == 0)
        #expect(guest.services == "\(switchAccess):\(reader):\(second)")
        _ = try guest.run(ScreenReader.changeCommand(turningOn: false, services: [reader, second]))
        #expect(guest.services == switchAccess)
        #expect(guest.accessibilityEnabled == "1")
    }

    @Test func aChangeWaitsUpToFiveSecondsForTheReaderToBind() throws {
        // The reader binds late: the third wait is the first to see it.
        let guest = try FakeAndroid(packages: installed)
        try guest.set(services: [switchAccess])
        try guest.write("after-sleep", #"""
            [ "$(wc -l <"$FAKE/sleeps")" -ge 3 ] && printf 1 >"$FAKE/u0/touch_exploration_enabled"
            exit 0
            """#)
        let late = try #require(ScreenReader.parse(try guest.run(
            ScreenReader.changeCommand(turningOn: true, services: [reader]))))
        #expect(late.isOn && late.touchExploration)
        #expect(guest.sleeps.count == 3)

        // One that never binds is read five times, a second apart, and not more.
        let never = try FakeAndroid(packages: installed)
        try never.set(services: [switchAccess])
        let missed = try #require(ScreenReader.parse(try never.run(
            ScreenReader.changeCommand(turningOn: true, services: [reader]))))
        #expect(!missed.isOn && missed.enabledServices == [switchAccess, reader])
        #expect(never.sleeps.count == 5 && never.sleeps.allSatisfy { $0 == "sleep 1" })
    }

    @Test func turningOffAndTurningOnTalkBackDoNotWait() throws {
        let guest = try FakeAndroid(packages: installed)
        try guest.set(services: [reader, talkBack])
        try guest.put("touch_exploration_enabled", "1")
        _ = try guest.run(ScreenReader.changeCommand(turningOn: false, services: [talkBack]))
        // Another reader is left listed: the report waits a second, as a read does.
        #expect(guest.sleeps.count == 1)
        let alone = try FakeAndroid(packages: installed)
        _ = try alone.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
        #expect(alone.sleeps.isEmpty)
    }

    @Test func aChangeThatCouldNotWriteFails() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [switchAccess])
        try guest.fail("fail-put-enabled_accessibility_services")
        let result = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
        #expect(result.exitCode != 0)
        #expect(guest.services == switchAccess)

        let second = try FakeAndroid()
        try second.set(services: [switchAccess])
        try second.fail("fail-put-accessibility_enabled")
        #expect(try second.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack])).exitCode != 0)
    }

    @Test func aChangeWhoseReadFailsFailsBeforeItWrites() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [switchAccess])
        try guest.fail("fail-get")
        let result = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
        #expect(result.exitCode != 0)
        #expect(!guest.log.contains { $0.contains(" put ") })
    }

    // MARK: The user, the live list and the writes

    @Test func aFailedLookupOfTheUserStopsEveryCommandWhateverItPrinted() throws {
        // `am get-current-user` printed a number and failed: the number is
        // not the user.
        let guest = try FakeAndroid(user: "10")
        try guest.set(services: [switchAccess])
        try guest.fail("fail-user")
        for command in [
            ScreenReader.stateCommand, ScreenReader.settingsCommand,
            ScreenReader.changeCommand(turningOn: true, services: [talkBack]),
            ScreenReader.changeCommand(turningOn: false, services: [talkBack]),
        ] {
            let result = try guest.run(command)
            #expect(result.exitCode != 0, "\(command.prefix(40))")
            #expect(ScreenReader.parse(result) == nil)
        }
        #expect(guest.log.isEmpty)
        #expect(guest.services == switchAccess)
    }

    @Test func aListThatIsNotOneIsRefusedBeforeAnythingIsWritten() throws {
        let tooMany = (0..<65).map { "a\($0)/.A" }.joined(separator: ":")
        let tooLong = String(repeating: "p/.B:", count: 1700) + "p/.B"
        let hostile = [
            "*", "a", "a/b/c", "/.A", "a/", "a/.A::b/.B", ":a/.A", "a/.A:", "a b/.B", "a/.A;touch x",
            "a/.A\nb/.B", "$(touch x)/.A", "a/.A\u{7}", tooMany, tooLong, "a/.\u{E9}",
        ]
        for value in hostile {
            for on in [true, false] {
                let guest = try FakeAndroid()
                try guest.setRaw(services: value)
                let result = try guest.run(ScreenReader.changeCommand(turningOn: on, services: [talkBack]))
                #expect(result.exitCode != 0, "\(value.prefix(20)) was written back")
                #expect(!guest.wrote, "\(value.prefix(20)) was followed by a write")
                #expect(guest.services == value, "\(value.prefix(20)) was changed")
            }
        }
    }

    @Test func aListIsNeverReadAsFilePatterns() throws {
        // `*` in a shell that splits the value would name the files beside it,
        // and `*/*` files whose names look like components.
        for value in ["*", "*/*", "?/??"] {
            let guest = try FakeAndroid()
            try guest.setRaw(services: value)
            let result = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
            #expect(result.exitCode != 0, "\(value)")
            #expect(guest.services == value, "\(value)")
            #expect(!guest.wrote, "\(value)")
        }
    }

    @Test func anEmptyAndANullListAreLists() throws {
        for value in ["", "null"] {
            let guest = try FakeAndroid()
            try value.isEmpty ? guest.setRaw(services: "") : guest.write("u0-null", "")
            let result = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
            #expect(result.exitCode == 0, "\(value)")
            #expect(guest.services == talkBack)
            #expect(guest.accessibilityEnabled == "1")
        }
    }

    @Test func eachWriteAndTheDeleteThatFailsFailsTheChange() throws {
        // Turning on: the list's write, then accessibility's.
        for failing in ["fail-put-enabled_accessibility_services", "fail-put-accessibility_enabled"] {
            let guest = try FakeAndroid()
            try guest.set(services: [switchAccess])
            try guest.fail(failing)
            #expect(try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack])).exitCode != 0, "\(failing)")
        }
        // Turning off the last one: the delete, then accessibility's write.
        for failing in ["fail-delete", "fail-put-accessibility_enabled"] {
            let guest = try FakeAndroid()
            try guest.set(services: [talkBack])
            try guest.fail(failing)
            let result = try guest.run(ScreenReader.changeCommand(turningOn: false, services: [talkBack]))
            #expect(result.exitCode != 0, "\(failing)")
        }
        // A delete that failed leaves accessibility on and the list as it was;
        // nothing turned it off behind it.
        let guest = try FakeAndroid()
        try guest.set(services: [talkBack])
        try guest.fail("fail-delete")
        _ = try guest.run(ScreenReader.changeCommand(turningOn: false, services: [talkBack]))
        #expect(guest.services == talkBack && guest.accessibilityEnabled == "1")
        #expect(!guest.log.contains { $0.contains("put secure accessibility_enabled 0") })
    }

    @Test func aWriteThatLeftTheListAndAccessibilityApartIsNotOn() throws {
        // The list took the write and accessibility's did not: the command
        // fails, and a read of what is left is a state that is not "on".
        let guest = try FakeAndroid()
        try guest.set(services: [switchAccess])
        try guest.fail("fail-put-accessibility_enabled")
        #expect(try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack])).exitCode != 0)
        #expect(guest.services == "\(switchAccess):\(talkBack)")
        let left = try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand)))
        #expect(left.enabledServices.contains(talkBack))
        #expect(left.accessibilitySetting == true && left.isConsistent && left.isOn, "Android's own flag was already on")

        let bare = try FakeAndroid()
        try bare.set(services: [], enabled: false)
        try bare.fail("fail-put-accessibility_enabled")
        #expect(try bare.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack])).exitCode != 0)
        let apart = try #require(ScreenReader.parse(try bare.run(ScreenReader.stateCommand)))
        #expect(apart.enabledServices == [talkBack])
        #expect(!apart.isConsistent && !apart.isOn)
    }

    @Test func aReadbackThatFailsAfterTheWritesIsNotAState() throws {
        let guest = try FakeAndroid()
        try guest.set(services: [switchAccess])
        try guest.fail("fail-get-after-write")
        let result = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
        // The writes happened; the report's own read did not, and says so.
        #expect(guest.services == "\(switchAccess):\(talkBack)")
        #expect(ScreenReader.parse(result) == nil)
    }

    @Test func eachAndroidUserHasAStoreOfItsOwn() throws {
        let guest = try FakeAndroid(user: "10")
        try guest.set(services: [other], user: "0")
        try guest.set(services: [switchAccess], user: "10")
        _ = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [talkBack]))
        #expect(guest.services(of: "10") == "\(switchAccess):\(talkBack)")
        #expect(guest.services(of: "0") == other)
        #expect(guest.accessibilityEnabled(of: "0") == "1")
        _ = try guest.run(ScreenReader.changeCommand(turningOn: false, services: [talkBack]))
        #expect(guest.services(of: "10") == switchAccess)
        #expect(guest.services(of: "0") == other)
        let state = try #require(ScreenReader.parse(try guest.run(ScreenReader.stateCommand)))
        #expect(state.enabledServices == [switchAccess])
    }

    @Test func aServiceNameCannotBreakOutOfTheCommand() throws {
        let guest = try FakeAndroid(packages: ["x"])
        let hostile = "x/.Y';touch \(guest.directory.path)/pwned;'"
        _ = try guest.run(ScreenReader.changeCommand(turningOn: true, services: [hostile]))
        #expect(guest.services == hostile)
        #expect(!FileManager.default.fileExists(atPath: guest.directory.appendingPathComponent("pwned").path))
    }

    // MARK: Android's page

    @Test func theAccessibilityPageOpensForTheForegroundUser() throws {
        let guest = try FakeAndroid(user: "0")
        #expect(try guest.run(ScreenReader.settingsCommand).exitCode == 0)
        #expect(guest.log == ["am start --user 0 -a android.settings.ACCESSIBILITY_SETTINGS"])
        try guest.fail("fail-start")
        #expect(try guest.run(ScreenReader.settingsCommand).exitCode != 0)
    }
}
