// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The guest's stored Face ID choice: off for a new guest and for one stored
/// before the switch existed, kept across a round trip beside the others, and
/// kept by Android's own factory reset like the other choices.
struct GuestFaceIDSwitchTests {
    @Test func aGuestStoredBeforeTheSwitchExistedHasItOff() throws {
        let stored = Data(
            "{\"cores\":4,\"memoryMiB\":3072,\"capacityGiB\":16,\"microphone\":false,\"includeInBackups\":false}".utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: stored).faceID == false)
        #expect(Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16).faceID == false)
    }

    @Test func aStoredValueOfAnotherKindIsNoChoice() throws {
        let stored = Data(
            "{\"cores\":4,\"memoryMiB\":3072,\"capacityGiB\":16,\"microphone\":false,\"includeInBackups\":false,\"faceID\":\"yes\"}"
                .utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: stored).faceID == false)
    }

    @Test func theChoiceRoundTripsAndNoOtherChoiceMovesWithIt() throws {
        var guest = Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16)
        guest.faceID = true
        let again = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest))
        #expect(again.faceID && again == guest)
        #expect(!again.camera && !again.location && !again.clipboard && again.haptics)
        var other = Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16)
        other.clipboard = true
        #expect(!other.faceID)
        let stored = try String(decoding: JSONEncoder().encode(guest), as: UTF8.self)
        #expect(stored.contains("\"faceID\":true"))
    }

    @Test func androidsOwnFactoryResetKeepsTheChoice() {
        var guest = Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16)
        guest.faceID = true
        #expect(guest.erased.faceID)
    }
}
