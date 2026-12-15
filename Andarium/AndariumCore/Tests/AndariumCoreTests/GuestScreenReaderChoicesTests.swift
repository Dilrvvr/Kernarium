// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// What a guest remembers of Android's screen reader: that the card that
/// offers a screen reader was declined for good, the other reader last in use,
/// and the services seen to be no reader. All are empty for a new guest and for
/// one stored before they existed, survive a round trip beside the other
/// choices, are read leniently, are learned from what Android reports, and go
/// with the guest's data.
struct GuestScreenReaderChoicesTests {
    private let talkBack = ScreenReader.services[0]
    private let reader = "com.example.reader/com.example.reader.ReaderService"
    private let second = "com.example.reader/com.example.reader.SecondService"
    private let menu = "com.example.menu/com.example.menu.MenuService"
    private let vault = "com.example.vault/com.example.vault.FillService"

    private func guest() -> Guest { Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16) }

    @Test func aGuestStoredBeforeTheChoicesExistedRemembersNothing() throws {
        let stored = Data(
            "{\"cores\":4,\"memoryMiB\":3072,\"capacityGiB\":16,\"microphone\":false,\"includeInBackups\":false}".utf8)
        let loaded = try JSONDecoder().decode(Guest.self, from: stored)
        #expect(loaded.screenReader == ScreenReaderChoices() && loaded.screenReader.isEmpty)
        #expect(!loaded.screenReader.cardDeclined && loaded.screenReader.lastReaders.isEmpty)
        #expect(loaded.screenReader.notReaders.isEmpty)
        #expect(guest().screenReader.isEmpty)
    }

    @Test func theChoicesSurviveAStoreAndLoadBesideTheOthers() throws {
        var original = guest()
        original.screenReader = ScreenReaderChoices(cardDeclined: true, lastReaders: [reader, second], notReaders: [menu])
        original.clipboard = true
        let again = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(original))
        #expect(again == original)
        #expect(again.screenReader.cardDeclined && again.screenReader.lastReaders == [reader, second])
        #expect(again.screenReader.notReaders == [menu] && again.clipboard)
        #expect(!again.bluetooth && !again.camera)
        // One choice does not move the others.
        var declined = guest()
        declined.screenReader.cardDeclined = true
        #expect(declined.screenReader.lastReaders.isEmpty && declined.screenReader.notReaders.isEmpty)
        var remembered = guest()
        remembered.screenReader.lastReaders = [reader]
        #expect(!remembered.screenReader.cardDeclined)
    }

    @Test func aStoredValueOfAnotherKindIsNoChoiceAndNeverFailsTheLoad() throws {
        let bad = [
            #""screenReader":"yes""#,
            #""screenReader":{"cardDeclined":"yes","lastReaders":7,"notReaders":"x"}"#,
            #""screenReader":{"cardDeclined":true,"lastReaders":["not a component"]}"#,
            #""screenReader":{"cardDeclined":true,"lastReaders":["a/b/c"],"notReaders":[3]}"#,
            #""screenReader":{"cardDeclined":true,"lastReaders":[""]}"#,
            #""screenReader":{"cardDeclined":true,"lastReaders":null,"notReaders":null}"#,
        ]
        for value in bad {
            let stored = Data(
                "{\"cores\":4,\"memoryMiB\":3072,\"capacityGiB\":16,\"microphone\":false,\"includeInBackups\":false,\(value)}".utf8)
            let loaded = try JSONDecoder().decode(Guest.self, from: stored)
            #expect(loaded.screenReader.lastReaders.isEmpty && loaded.screenReader.notReaders.isEmpty, "\(value)")
            #expect(loaded.cores == 4 && loaded.capacityGiB == 16, "\(value)")
        }
        // A good decline beside a bad component is kept.
        let mixed = Data(
            #"{"cores":4,"memoryMiB":3072,"capacityGiB":16,"microphone":false,"includeInBackups":false,"screenReader":{"cardDeclined":true,"lastReaders":["x"]}}"#.utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: mixed).screenReader.cardDeclined)
    }

    @Test func theRecordHoldsNoTalkBackOneReadersPackageAndEachComponentOnce() {
        for service in ScreenReader.services {
            #expect(ScreenReaderChoices(lastReaders: [service]).lastReaders.isEmpty)
            #expect(ScreenReaderChoices(notReaders: [service]).notReaders.isEmpty)
        }
        #expect(ScreenReaderChoices(lastReaders: [reader]).lastReaders == [reader])
        #expect(ScreenReaderChoices(lastReaders: ["$(x)/.Y"]).lastReaders.isEmpty)
        // One package: the components of another are not the reader's.
        #expect(ScreenReaderChoices(lastReaders: [reader, menu, second, reader]).lastReaders == [reader, second])
        // A reader is no non-reader, and the latest services are kept.
        #expect(ScreenReaderChoices(lastReaders: [reader], notReaders: [reader, menu]).notReaders == [menu])
        let many = (0..<40).map { "com.example.s\($0)/.S" }
        #expect(ScreenReaderChoices(notReaders: many).notReaders == Array(many.suffix(ScreenReaderChoices.maximumNotReaders)))
    }

    @Test func erasingTheGuestsDataForgetsAll() {
        var original = guest()
        original.screenReader = ScreenReaderChoices(cardDeclined: true, lastReaders: [reader], notReaders: [menu])
        original.microphone = true
        let erased = original.erased
        #expect(erased.screenReader.isEmpty)
        #expect(erased.microphone)
    }

    // MARK: What the record learns

    private func state(
        _ services: [String], touch: Bool, accessibility: Bool? = nil, boot: Bool = true
    ) -> ScreenReaderState {
        ScreenReaderState(
            installedService: talkBack, enabledServices: services, accessibilitySetting: accessibility,
            touchExploration: touch, bootCompleted: boot)
    }

    @Test func aReaderInUseAloneIsRecordedAndTheOtherServicesAreNot() {
        let none = ScreenReaderChoices()
        #expect(none.noticing(state([reader], touch: true), previous: nil).lastReaders == [reader])
        // Another package's service that did not explore by touch is no reader's.
        #expect(none.noticing(state([menu], touch: false), previous: nil).lastReaders.isEmpty)
        // Services of two packages, first seen together: not told apart.
        #expect(none.noticing(state([menu, reader], touch: true), previous: nil).lastReaders.isEmpty)
        // The services of one package are recorded together.
        #expect(none.noticing(state([reader, second], touch: true), previous: nil).lastReaders == [reader, second])
        // Nothing before Android has booted.
        #expect(none.noticing(state([reader], touch: true, boot: false), previous: nil).lastReaders.isEmpty)
    }

    @Test func aServiceSeenTwiceWithoutTouchExplorationIsLearnedToBeNoReader() {
        var choices = ScreenReaderChoices()
        let quiet = state([menu], touch: false)
        // One reading is not enough: a reader that binds late looks the same.
        choices = choices.noticing(quiet, previous: nil)
        #expect(choices.notReaders.isEmpty)
        choices = choices.noticing(quiet, previous: quiet)
        #expect(choices.notReaders == [menu])
        // Then the reader beside it is told from it: the menu on, the reader on.
        let both = state([menu, reader], touch: true)
        #expect(choices.noticing(both, previous: quiet).lastReaders == [reader])
        // A later reading with the service bound and exploring unlearns it
        // where it is alone: it is the reader.
        let alone = state([menu], touch: true)
        let again = choices.noticing(alone, previous: quiet)
        #expect(again.lastReaders == [menu] && again.notReaders.isEmpty)
    }

    @Test func nothingIsLearnedWhereServicesCannotHaveBoundOrNothingWasOn() {
        let quiet = state([menu], touch: false)
        // Accessibility off or not booted: the list says nothing of binding.
        let off = state([menu], touch: false, accessibility: false)
        #expect(ScreenReaderChoices().noticing(off, previous: off).notReaders.isEmpty)
        let booting = state([menu], touch: false, boot: false)
        #expect(ScreenReaderChoices().noticing(booting, previous: booting).notReaders.isEmpty)
        // Only services listed in both readings count.
        #expect(ScreenReaderChoices().noticing(state([menu, vault], touch: false), previous: quiet).notReaders == [menu])
        // A recorded reader is never learned to be none.
        let recorded = ScreenReaderChoices(lastReaders: [reader])
        let silent = state([reader], touch: false)
        #expect(recorded.noticing(silent, previous: silent).notReaders.isEmpty)
        #expect(recorded.noticing(silent, previous: silent).lastReaders == [reader])
    }

    @Test func talkBackInUseAloneForgetsTheOtherReader() {
        let recorded = ScreenReaderChoices(lastReaders: [reader], notReaders: [menu])
        // TalkBack alone, or beside a service known to be no reader.
        #expect(recorded.noticing(state([talkBack], touch: true), previous: nil).lastReaders.isEmpty)
        #expect(recorded.noticing(state([talkBack, menu], touch: true), previous: nil).lastReaders.isEmpty)
        // Beside the recorded reader it is not alone, nor beside an unknown service.
        #expect(recorded.noticing(state([talkBack, reader], touch: true), previous: nil).lastReaders == [reader])
        #expect(recorded.noticing(state([talkBack, vault], touch: true), previous: nil).lastReaders == [reader])
        // Off: nothing is seen in use, and the record stays.
        #expect(recorded.noticing(state([], touch: false), previous: nil).lastReaders == [reader])
        // Another reader replaces it.
        #expect(recorded.noticing(state([vault], touch: true), previous: nil).lastReaders == [vault])
        // The record's other fields stay.
        let declined = ScreenReaderChoices(cardDeclined: true, lastReaders: [reader])
        #expect(declined.noticing(state([talkBack], touch: true), previous: nil).cardDeclined)
    }
}
