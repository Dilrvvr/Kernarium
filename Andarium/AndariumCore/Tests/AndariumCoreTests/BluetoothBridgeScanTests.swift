// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// The radio's scan: how often it is started whoever asks, and when a scan that only learns a key stops.
struct BluetoothBridgeScanTests {
    private func starts(_ rig: BridgeRig) -> Int {
        rig.radio.calls.filter { if case .scanning(true, _) = $0 { return true } else { return false } }.count
    }

    @Test func theRadioScanIsStartedAtMostTwiceASecondWhoeverAsks() {
        let rig = BridgeRig()
        let unknown = BridgeRig.address(of: BridgeRig.key(50))
        // The guest's connect to an address nobody has heard starts a scan that learns it, and a cancel stops it:
        // three such cycles within one clock instant.
        rig.command(0x2011, BluetoothRig.acceptEntry(unknown))
        for _ in 0..<3 {
            rig.command(0x200d, BluetoothRig.createConnection(peer: HciAddress(type: 0, bytes: []), policy: 1))
            rig.command(0x200e)
        }
        rig.command(0x200d, BluetoothRig.createConnection(peer: HciAddress(type: 0, bytes: []), policy: 1))
        #expect(starts(rig) == BluetoothLimits.scanStartsPerSecond)
        // The start that was held goes out when the second has passed, and the radio scans again.
        #expect(rig.bridge.nextDeadline != nil)
        #expect(rig.radio.scanning == false)
        rig.advance(milliseconds: 1000)
        #expect(starts(rig) == BluetoothLimits.scanStartsPerSecond + 1)
        #expect(rig.radio.scanning)
    }

    @Test func aStopIsNeverHeldAndAHeldStartThatIsNoLongerWantedIsNeverMade() {
        let rig = BridgeRig()
        for _ in 0..<3 {
            rig.bridge.setScanning(true)
            rig.bridge.setScanning(false)
        }
        rig.bridge.setScanning(true)
        #expect(starts(rig) == 2)
        #expect(rig.radio.scanning == true || rig.bridge.nextDeadline != nil)
        rig.bridge.setScanning(false)
        #expect(rig.radio.scanning == false)
        rig.advance(milliseconds: 2000)
        #expect(starts(rig) == 2)
        #expect(rig.bridge.nextDeadline == nil)
    }

    @Test func powerRecoveryStartsTheScanThroughTheSameLimit() {
        let rig = BridgeRig()
        rig.bridge.setScanning(true)
        for _ in 0..<3 {
            rig.bridge.radioPower(.off)
            rig.bridge.radioPower(.on)
        }
        rig.settle()
        #expect(starts(rig) == BluetoothLimits.scanStartsPerSecond)
        rig.advance(milliseconds: 1000)
        #expect(rig.radio.scanning)
        #expect(starts(rig) == BluetoothLimits.scanStartsPerSecond + 1)
    }

    @Test func aScanThatOnlyLearnsAKeyStopsWhenTheWantedPeerIsLearnedAtCapacityToo() {
        let rig = BridgeRig()
        for number in 0..<BluetoothLimits.peerKeys {
            rig.bridge.radioAdvertisement(Advertisement(peer: PeerKey(bytes: [UInt8(number & 0xff), UInt8(number >> 8), 9])))
        }
        #expect(rig.bridge.peerCount == BluetoothLimits.peerKeys)
        let newcomer = PeerKey(bytes: [0xee, 0xee, 9])
        rig.bridge.setWanted([BridgeRig.address(of: newcomer)])
        #expect(rig.radio.scanning && !rig.radio.allowingDuplicates)
        // Hearing it evicts another peer: the table's size is the same, and the wanted key is known now.
        rig.bridge.radioAdvertisement(Advertisement(peer: newcomer))
        #expect(rig.bridge.peerCount == BluetoothLimits.peerKeys)
        #expect(rig.radio.scanning == false)
    }
}
