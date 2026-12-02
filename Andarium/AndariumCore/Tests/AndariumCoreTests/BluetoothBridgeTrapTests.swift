// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// Paths on which a value from the radio or a table at its bound used to trap the host. Each runs in a child
/// process so that a regression fails the test and not the whole run.
@Suite(.exitTestsGuarded)
struct BluetoothBridgeTrapTests {
    @Test func anAdvertisementAtCapacityEvictsWhileAWantedAddressIsPinnedWithoutOverlappingAccess() async {
        await #expect(processExitsWith: .success) {
            let rig = BridgeRig()
            // A full table, and a guest connect that wants the address of one of its peers.
            for number in 0..<BluetoothLimits.peerKeys {
                rig.bridge.radioAdvertisement(Advertisement(peer: PeerKey(bytes: [UInt8(number & 0xff), UInt8(number >> 8), 9])))
            }
            // The least recently heard peer is the wanted one: eviction has to pass it by.
            let wanted = BridgeRig.address(of: PeerKey(bytes: [0, 0, 9]))
            rig.bridge.setWanted([wanted])
            #expect(rig.bridge.peerCount == BluetoothLimits.peerKeys)
            rig.bridge.radioAdvertisement(Advertisement(peer: PeerKey(bytes: [0xff, 0xff, 9])))
            // The newcomer is kept, the least recently heard peer that was not wanted went, and the wanted one stayed.
            let kept = rig.bridge.peerCount == BluetoothLimits.peerKeys && rig.bridge.counters.peerEvictions == 1
            rig.bridge.radioPower(.on)
            let connects = rig.bridge.connect(wanted, attempt: HciConnectAttempt(raw: 1))
            exit(kept && connects ? 0 : 1)
        }
    }

    @Test func aRadioThatReportsTheLargestWriteLengthGetsTheLargestMTU() async {
        await #expect(processExitsWith: .success) {
            let rig = BridgeRig()
            let box = ScriptedPeripheral.box(key: BridgeRig.key(1))
            box.maximumWriteWithoutResponse = Int.max
            let link = rig.link(box)
            exit(rig.request(link.handle, [0x02, 0x05, 0x02]) == [0x03, 0x05, 0x02] ? 0 : 1)
        }
    }

    @Test func aRadioThatReportsTheSmallestWriteLengthGetsTheSmallestMTU() async {
        await #expect(processExitsWith: .success) {
            let rig = BridgeRig()
            let box = ScriptedPeripheral.box(key: BridgeRig.key(1))
            box.maximumWriteWithoutResponse = Int.min
            let link = rig.link(box)
            exit(rig.request(link.handle, [0x02, 0x05, 0x02]) == [0x03, 0x17, 0x00] ? 0 : 1)
        }
    }
}
