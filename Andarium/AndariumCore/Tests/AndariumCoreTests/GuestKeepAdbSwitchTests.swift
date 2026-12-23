// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The guest's stored choice to keep ADB over network on: off for a new guest
/// and for one stored before the choice existed, and kept across a round trip.
struct GuestKeepAdbSwitchTests {
    @Test func aGuestStoredBeforeTheSwitchExistedHasItOff() throws {
        let stored = Data(
            "{\"cores\":4,\"memoryMiB\":3072,\"capacityGiB\":16,\"microphone\":false,\"includeInBackups\":false}".utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: stored).keepAdbOverNetwork == false)
        #expect(Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16).keepAdbOverNetwork == false)
    }

    @Test func theChoiceRoundTrips() throws {
        var guest = Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16)
        guest.keepAdbOverNetwork = true
        let again = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest))
        #expect(again.keepAdbOverNetwork && again == guest)
    }
}
