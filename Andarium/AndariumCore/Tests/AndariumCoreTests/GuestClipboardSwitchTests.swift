// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The guest's stored clipboard choice: off for a new guest and for one stored
/// before the switch existed, and kept across a round trip beside the others.
struct GuestClipboardSwitchTests {
    @Test func aGuestStoredBeforeTheSwitchExistedHasItOff() throws {
        let stored = Data(
            "{\"cores\":4,\"memoryMiB\":3072,\"capacityGiB\":16,\"microphone\":false,\"includeInBackups\":false}".utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: stored).clipboard == false)
        #expect(Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16).clipboard == false)
    }

    @Test func theChoiceRoundTripsAndNoOtherChoiceMovesWithIt() throws {
        var guest = Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16)
        guest.clipboard = true
        let again = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest))
        #expect(again.clipboard && again == guest)
        #expect(!again.bluetooth && !again.camera && !again.location && again.haptics)
        var other = Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16)
        other.bluetooth = true
        #expect(!other.clipboard)
        let stored = try String(decoding: JSONEncoder().encode(guest), as: UTF8.self)
        #expect(stored.contains("\"clipboard\":true"))
    }
}
