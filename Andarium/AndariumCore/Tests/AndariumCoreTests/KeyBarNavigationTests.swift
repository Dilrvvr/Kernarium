// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

// Android's navigation while the key bar shows (`KeyBarNavigation.swift`): what the overlay list
// says, that the person's own choice is recorded before anything changes and taken back after,
// that the person's own later change is never undone, and that a guest that does not answer
// leaves what was recorded as it was. The guest is a stand-in that holds the overlays as Android
// does: choosing one exclusively turns the others off.

private let navbar = "com.android.internal.systemui.navbar."

private actor Android {
    var enabled: String?
    private(set) var commands: [String] = []
    /// For each command that changes anything: whether a record stood when it came.
    private(set) var changesSawARecord: [Bool] = []
    var answers = true
    var takesChanges = true

    init(enabled: String? = nil) { self.enabled = enabled.map { navbar + $0 } }

    func noteChange(recorded: Bool) { changesSawARecord.append(recorded) }
    func setAnswers(_ value: Bool) { answers = value }
    func setTakesChanges(_ value: Bool) { takesChanges = value }
    func person(chooses name: String?) { enabled = name.map { navbar + $0 } }

    func run(_ command: String) throws -> String {
        guard answers else { throw CancellationError() }
        commands.append(command)
        if command == KeyBarNavigation.readCommand {
            var lines = ["android"]
            for name in ["threebutton", "twobutton", "gestural", "gestural_wide_back", "transparent"] {
                lines.append("[\(enabled == navbar + name ? "x" : " ")] " + navbar + name)
            }
            lines.append("[x] com.example.theme")
            return lines.joined(separator: "\n") + "\n"
        }
        guard takesChanges else { return "Error: not allowed" }
        if command.hasPrefix("cmd overlay enable-exclusive --category ") {
            enabled = String(command.dropFirst("cmd overlay enable-exclusive --category ".count))
        } else if command.hasPrefix("cmd overlay disable "),
            enabled == String(command.dropFirst("cmd overlay disable ".count))
        {
            enabled = nil
        }
        return ""
    }

    var changes: [String] { commands.filter { $0 != KeyBarNavigation.readCommand } }
}

@MainActor private final class Memory {
    var record: KeyBarNavigation.Record?
    var refuses = false
    var android: Android
    init(_ android: Android) { self.android = android }

    func control() -> KeyBarNavigationControl {
        let android = self.android
        return KeyBarNavigationControl(
            shell: { command, _ in try await android.run(command) },
            load: { [self] in record },
            store: { [self] value in
                guard !refuses else { return false }
                record = value
                return true
            })
    }
}

struct KeyBarNavigationListTests {
    @Test func theLastEnabledNavigationOverlayIsThePersonsMode() {
        let none = "android\n[ ] \(navbar)threebutton\n[ ] \(navbar)gestural\n"
        #expect(KeyBarNavigation.enabled(in: none) == nil)
        #expect(!KeyBarNavigation.isGestural(none))
        let three = "[x] \(navbar)threebutton\n[ ] \(navbar)gestural\n"
        #expect(KeyBarNavigation.enabled(in: three) == navbar + "threebutton")
        let gestural = "[ ] \(navbar)threebutton\n[x] \(navbar)gestural\n"
        #expect(KeyBarNavigation.isGestural(gestural))
        // The sensitivity variants are gesture navigation as well; other overlays are none.
        #expect(KeyBarNavigation.isGestural("[x] \(navbar)gestural_wide_back\n"))
        #expect(KeyBarNavigation.enabled(in: "[x] \(navbar)transparent\n[x] com.example.theme\n") == nil)
        #expect(KeyBarNavigation.enabled(in: "[x] \(navbar)gestural_Odd\n[x] \(navbar)threebuttonx\n") == nil)
        #expect(KeyBarNavigation.enabled(in: "") == nil)
    }

    @Test func theCommandsNameThePackagesAlone() {
        #expect(KeyBarNavigation.enterCommand == "cmd overlay enable-exclusive --category \(navbar)gestural")
        #expect(KeyBarNavigation.Record(previous: nil).restoreCommand == "cmd overlay disable \(navbar)gestural")
        #expect(
            KeyBarNavigation.Record(previous: navbar + "twobutton").restoreCommand
                == "cmd overlay enable-exclusive --category \(navbar)twobutton")
    }
}

@MainActor
struct KeyBarNavigationControlTests {
    @Test func theBarsFirstShowRecordsTheDefaultBeforeChoosingGestures() async {
        let android = Android()
        let memory = Memory(android)
        #expect(await memory.control().enter() == .entered)
        #expect(memory.record == KeyBarNavigation.Record(previous: nil))
        #expect(await android.enabled == navbar + "gestural")
        #expect(await android.changes == [KeyBarNavigation.enterCommand])
        // A restore puts Android's default back and leaves nothing recorded.
        #expect(await memory.control().restore() == .restored)
        #expect(memory.record == nil)
        #expect(await android.enabled == nil)
    }

    @Test func thePersonsOwnOverlayIsWhatComesBack() async {
        let android = Android(enabled: "twobutton")
        let memory = Memory(android)
        let control = memory.control()
        #expect(await control.enter() == .entered)
        #expect(memory.record == KeyBarNavigation.Record(previous: navbar + "twobutton"))
        #expect(await android.enabled == navbar + "gestural")
        #expect(await control.restore() == .restored)
        #expect(await android.enabled == navbar + "twobutton")
        #expect(memory.record == nil)
    }

    @Test func gestureNavigationThatWasAlreadyThePersonsChoiceIsLeftAlone() async {
        let android = Android(enabled: "gestural_wide_back")
        let memory = Memory(android)
        #expect(await memory.control().enter() == .unchanged)
        #expect(memory.record == nil)
        #expect(await android.changes.isEmpty)
        // And taking nothing back changes nothing.
        #expect(await memory.control().restore() == .unchanged)
        #expect(await android.changes.isEmpty)
    }

    @Test func aRunThatEndedWithoutTakingItBackKeepsItsRecordAndChangesNothingAgain() async {
        // Gesture navigation in force and a record from the earlier run: the next run that has a bar
        // keeps both, so Android's navigation does not change twice for one bar.
        let android = Android(enabled: "gestural")
        let memory = Memory(android)
        memory.record = KeyBarNavigation.Record(previous: navbar + "threebutton")
        #expect(await memory.control().enter() == .entered)
        #expect(memory.record == KeyBarNavigation.Record(previous: navbar + "threebutton"))
        #expect(await android.changes.isEmpty)
        // The next start without a bar takes the person's choice back.
        #expect(await memory.control().restore() == .restored)
        #expect(await android.enabled == navbar + "threebutton")
        #expect(memory.record == nil)
    }

    @Test func aPersonsLaterChangeInAndroidIsNeverUndone() async {
        let android = Android()
        let memory = Memory(android)
        #expect(await memory.control().enter() == .entered)
        // The person chooses three buttons in Android's Settings during the run.
        await android.person(chooses: "threebutton")
        let before = await android.changes
        #expect(await memory.control().restore() == .unchanged)
        #expect(memory.record == nil)
        #expect(await android.enabled == navbar + "threebutton")
        #expect(await android.changes == before)
    }

    @Test func nothingIsChangedUntilTheRecordIsStored() async {
        let android = Android()
        let memory = Memory(android)
        memory.refuses = true
        #expect(await memory.control().enter() == .failed)
        #expect(await android.changes.isEmpty)
        #expect(await android.enabled == nil)
    }

    @Test func aChangeAndroidDidNotTakeLeavesNoRecordOfOurs() async {
        let android = Android(enabled: "threebutton")
        await android.setTakesChanges(false)
        let memory = Memory(android)
        #expect(await memory.control().enter() == .failed)
        #expect(memory.record == nil)
        #expect(await android.enabled == navbar + "threebutton")
    }

    @Test func aGuestThatDoesNotAnswerLeavesWhatWasRecorded() async {
        let android = Android()
        let memory = Memory(android)
        #expect(await memory.control().enter() == .entered)
        let recorded = memory.record
        await android.setAnswers(false)
        #expect(await memory.control().restore() == .failed)
        #expect(memory.record == recorded)
        #expect(await memory.control().enter() == .failed)
        #expect(memory.record == recorded)
        // It answers again: the record is still what takes the choice back.
        await android.setAnswers(true)
        #expect(await memory.control().restore() == .restored)
        #expect(await android.enabled == nil)
    }

    @Test func aRestoreAndroidDidNotTakeKeepsTheRecordForTheNextStart() async {
        let android = Android()
        let memory = Memory(android)
        #expect(await memory.control().enter() == .entered)
        await android.setTakesChanges(false)
        #expect(await memory.control().restore() == .failed)
        #expect(memory.record == KeyBarNavigation.Record(previous: nil))
        await android.setTakesChanges(true)
        #expect(await memory.control().restore() == .restored)
        #expect(memory.record == nil)
    }

    @Test func theRecordIsStoredBeforeTheOnlyCommandThatChangesAnything() async {
        // The order is the guarantee: a crash between the two leaves a record over a navigation that
        // was never changed, which the next restore drops, and never a change with no record.
        let android = Android()
        let memory = Memory(android)
        let control = KeyBarNavigationControl(
            shell: { command, _ in
                if command != KeyBarNavigation.readCommand {
                    await android.noteChange(recorded: await MainActor.run { memory.record != nil })
                }
                return try await android.run(command)
            },
            load: { memory.record },
            store: { value in
                memory.record = value
                return true
            })
        #expect(await control.enter() == .entered)
        #expect(await android.changesSawARecord == [true])
    }
}

struct GuestKeyBarNavigationRecordTests {
    private func guest() -> Guest { Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16) }

    @Test func aGuestStoredBeforeTheRecordExistedHasNone() throws {
        let stored = Data(
            "{\"cores\":4,\"memoryMiB\":3072,\"capacityGiB\":16,\"microphone\":false,\"includeInBackups\":false}".utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: stored).keyBarNavigation == nil)
        #expect(guest().keyBarNavigation == nil)
    }

    @Test func theRecordSurvivesAStoreAndLoadWithOrWithoutAPreviousOverlay() throws {
        for previous in [nil, navbar + "threebutton", navbar + "twobutton"] as [String?] {
            var original = guest()
            original.keyBarNavigation = KeyBarNavigation.Record(previous: previous)
            original.clipboard = true
            let again = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(original))
            #expect(again == original)
            #expect(again.keyBarNavigation == KeyBarNavigation.Record(previous: previous))
            #expect(again.clipboard)
        }
    }

    @Test func aStoredValueOfAnotherKindIsNoOverlayAndNeverFailsTheLoad() throws {
        // A name that is no navigation overlay, or is gesture navigation's own, would be the argument
        // of a command: neither is kept, and the record then names Android's default. A value that is
        // no record at all is none.
        let bad: [(String, KeyBarNavigation.Record?)] = [
            (#""keyBarNavigation":"yes""#, nil),
            (#""keyBarNavigation":{"previous":7}"#, KeyBarNavigation.Record(previous: nil)),
            (#""keyBarNavigation":{"previous":"rm -rf /"}"#, KeyBarNavigation.Record(previous: nil)),
            (#""keyBarNavigation":{"previous":"\#(navbar)gestural"}"#, KeyBarNavigation.Record(previous: nil)),
            (
                #""keyBarNavigation":{"previous":"\#(navbar)threebutton; reboot"}"#,
                KeyBarNavigation.Record(previous: nil)
            ),
        ]
        for (value, expected) in bad {
            let json = Data(
                "{\"cores\":4,\"memoryMiB\":3072,\"capacityGiB\":16,\"microphone\":false,\"includeInBackups\":false,\(value)}"
                    .utf8)
            let loaded = try JSONDecoder().decode(Guest.self, from: json)
            #expect(loaded.keyBarNavigation == expected, "\(value)")
            #expect(loaded.cores == 4)
        }
    }

    @Test func theRecordGoesWithTheGuestsData() {
        var original = guest()
        original.keyBarNavigation = KeyBarNavigation.Record(previous: navbar + "threebutton")
        #expect(original.erased.keyBarNavigation == nil)
    }
}
