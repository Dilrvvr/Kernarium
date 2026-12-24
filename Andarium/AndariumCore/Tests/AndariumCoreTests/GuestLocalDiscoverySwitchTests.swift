// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The guest's stored choice to let Android's apps find devices on the Wi-Fi:
/// off for a new guest and for one stored before the choice existed, kept
/// across a round trip and by a factory reset, which leaves this device's
/// choices alone.
struct GuestLocalDiscoverySwitchTests {
    private static let stored =
        "{\"cores\":4,\"memoryMiB\":3072,\"capacityGiB\":16,\"microphone\":false,\"includeInBackups\":false"

    @Test func aGuestStoredBeforeTheSwitchExistedHasItOff() throws {
        let data = Data("\(Self.stored)}".utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: data).localDiscovery == false)
        #expect(Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16).localDiscovery == false)
    }

    @Test func aValueOfAnotherKindReadsOff() throws {
        let data = Data("\(Self.stored),\"localDiscovery\":\"yes\"}".utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: data).localDiscovery == false)
    }

    @Test func theChoiceRoundTripsAndAFactoryResetKeepsIt() throws {
        var guest = Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16)
        guest.localDiscovery = true
        let again = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest))
        #expect(again.localDiscovery && again == guest)
        #expect(guest.erased.localDiscovery)
    }
}
