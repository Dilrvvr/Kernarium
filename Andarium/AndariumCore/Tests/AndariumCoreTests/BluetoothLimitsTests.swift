// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The numbers of `BluetoothLimits`, each pinned here and exceeded by the test
/// named beside it (the guest drives every one of them).
struct BluetoothLimitsTests {
    @Test func theBoundsAreTheNumbersOfTheDesign() {
        let second = BluetoothLimits.nanosecondsPerSecond
        // The stream: BluetoothWireTests (the readers' bounds and the closes)
        #expect(BluetoothLimits.helloBytes == 8)
        #expect(BluetoothLimits.helloTimeout == 5 * second)
        #expect(BluetoothLimits.commandParameters == 255)
        #expect(BluetoothLimits.aclData == 251)
        #expect(BluetoothLimits.controlBody == 32)
        #expect(BluetoothLimits.streamReadBuffer == 4096)
        #expect(BluetoothLimits.largestGuestFrame == 259)
        // Credits and links: BluetoothHciLinkTests (credits, flood, fifth link, handles)
        #expect(BluetoothLimits.leCredits == 16)
        #expect(BluetoothLimits.packetViolationsBeforeClose == 64)
        #expect(BluetoothLimits.links == 4)
        #expect(BluetoothLimits.largestHandle == 0x0eff)
        #expect(BluetoothLimits.creditBatch == 10_000_000)
        // Tables: BluetoothHciCommandTests (accept list) and BluetoothHciLinkTests
        #expect(BluetoothLimits.acceptList == 16)
        #expect(BluetoothLimits.pendingConnects == 8)
        #expect(BluetoothLimits.duplicateFilter == 256)
        #expect(BluetoothLimits.disconnectedPeers == 16)
        #expect(BluetoothLimits.unknownOpcodesKept == 64)
        // Output: BluetoothHciLinkTests (reports dropped, closed at 256 KiB)
        #expect(BluetoothLimits.outbound == 256 * 1024)
        #expect(BluetoothLimits.outboundForReports == 64 * 1024)
        // Rates
        #expect(BluetoothLimits.reportsPerPeerPerSecond == 10)
        #expect(BluetoothLimits.reportsPerSecond == 100)
        #expect(BluetoothLimits.scanStartsPerSecond == 2)
        #expect(BluetoothLimits.reconnectHoldOff == second)
        #expect(BluetoothLimits.inquiryLimit == 15 * second)
        #expect(BluetoothLimits.rssiRead == second)
        // The seam, the history and the races
        #expect(BluetoothLimits.outboundForLayer == 128 * 1024)
        #expect(BluetoothLimits.outboundRoom == 64 * 1024)
        #expect(BluetoothLimits.deferredLayerCalls == 64)
        #expect(BluetoothLimits.heardAddresses == 256)
        #expect(BluetoothLimits.connectRetryDelays == [second, 2 * second])
        #expect(BluetoothLimits.packetViolationWindow == 60 * second)
        #expect(BluetoothLimits.endedHandleGrace == 2 * second)
        #expect(BluetoothLimits.recentlyEndedHandles == 16)
        #expect(BluetoothLimits.streamStable == 60 * second)
        // Closes
        #expect(BluetoothLimits.violationClosesPerRun == 3)
        #expect(BluetoothLimits.reconnectDelays == [0.5, 1, 2, 4, 8])
        #expect(BluetoothLimits.memoryCeiling == 2 * 1024 * 1024)
        // The radio and the session: BluetoothRadioAttributionTests, BluetoothSessionPolicyTests, BluetoothSessionTests
        #expect(BluetoothLimits.radioEndWait == 2 * second)
        #expect(BluetoothLimits.radioChainTimeout == 20 * second)
        #expect(BluetoothLimits.radioConnectSpacing == second)
        #expect(BluetoothLimits.radioConnectsPerSecond == 8)
        #expect(BluetoothLimits.awayLimit == 180 * second)
        #expect(BluetoothLimits.connectAttemptInterval == 250_000_000)
        #expect(BluetoothLimits.connectAttemptBoundMilliseconds == 1000)
        #expect(BluetoothLimits.connectGiveUp == 60 * second)
    }

    @Test func theLEBufferTheControllerReportsIsTheBoundTheGuestIsHeldTo() {
        // LE Read Buffer Size answers 251 bytes by 16 packets, the bounds of an ACL packet and of the credits.
        #expect(BluetoothLimits.aclData == 251)
        #expect(BluetoothLimits.leCredits == 16)
        #expect(BluetoothLimits.acceptList == 16)
    }

    @Test func anAddressOfTheCommandsOwnIsLocallyAdministeredUnicastAndNeverZero() {
        for seed in [[UInt8](repeating: 0, count: 6), [UInt8](repeating: 0xff, count: 6), [1, 2, 3, 4, 5, 6], [0xaa, 0xbb]] {
            let address = HciAddress.randomLocal { _ in seed }
            #expect(address.bytes.count == 6)
            #expect(address.bytes[5] & 0x03 == 0x02)
            #expect(address.bytes.contains { $0 != 0 })
        }
        #expect(HciAddress(type: 0, text: "02:00:00:00:00:01")?.bytes == [1, 0, 0, 0, 0, 2])
        #expect(HciAddress(type: 0, text: "02:00:00:00:00") == nil)
        #expect(HciAddress(type: 0, text: "02:00:00:00:00:zz") == nil)
    }
}
