// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// Scanning, connecting and the life of a link, through the real controller, the real bridge and a scripted radio.
struct BluetoothBridgeLinkTests {
    private func reports(_ events: [BluetoothEvent]) -> [BluetoothEvent] { events.filter { $0.subevent == 0x02 } }

    // MARK: Advertisements

    @Test func anAdvertisementReachesTheGuestWithTheSyntheticAddressAndTheSynthesisedData() {
        let rig = BridgeRig()
        let key = BridgeRig.key(1)
        rig.add(ScriptedPeripheral.heartRate(key: key, name: "Heart"), heard: false)
        rig.scan(true)
        #expect(rig.radio.calls.contains(.scanning(true, allowDuplicates: true)))
        rig.radio.advertise(key)
        rig.settle()
        let heard = reports(rig.takeEvents())
        #expect(heard.count == 1)
        // subevent, number of reports, type ADV_IND, address type random, the address, the data, the rssi
        let parameters = heard[0].parameters
        #expect(Array(parameters[0..<3]) == [0x02, 1, 0x00])
        #expect(parameters[3] == 1)
        #expect(Array(parameters[4..<10]) == BridgeRig.address(of: key).bytes)
        let length = Int(parameters[10])
        #expect(Array(parameters[11..<11 + length]) == [2, 0x01, 0x06, 3, 0x03, 0x0d, 0x18, 6, 0x09] + Array("Heart".utf8))
        #expect(Int8(bitPattern: parameters[11 + length]) == -50)
        #expect(rig.bridge.counters.advertisementsHeard == 2)
    }

    @Test func anActiveScanGetsTheScanResponseAndANonConnectableBeaconIsNotConnectable() {
        let rig = BridgeRig()
        let beacon = ScriptedPeripheral.beacon(key: BridgeRig.key(2))
        rig.add(beacon, heard: false)
        rig.scan(true, active: true)
        rig.radio.advertise(beacon.key)
        rig.settle()
        let heard = reports(rig.takeEvents())
        // Not connectable and with no scan response: ADV_NONCONN_IND, and the active scan adds nothing.
        #expect(heard.count == 1)
        #expect(heard[0].parameters[1] == 1)
        #expect(heard[0].parameters[2] == 0x03)
        #expect(rig.radio.calls.contains(.connect(beacon.key)) == false)
    }

    @Test func aPeerWhoseAddressCollidesWithAnotherIsIgnored() {
        let radio = ScriptedRadio(clock: { 0 })
        var peers = PeerTable(salt: [1]) { _, _ in [0xc1, 2, 3, 4, 5, 6] }
        let bridge = BluetoothBridge(radio: radio, clock: { 0 }, post: { _ in }, peers: peers)
        radio.events = bridge
        bridge.radioAdvertisement(Advertisement(peer: BridgeRig.key(1)))
        bridge.radioAdvertisement(Advertisement(peer: BridgeRig.key(2)))
        #expect(bridge.counters.peerCollisions == 1)
        #expect(bridge.peerCount == 1)
        peers.removeAll()
    }

    @Test func theScanOfTheRadioFollowsTheGuestsScanAndStopsWhenItStops() {
        let rig = BridgeRig()
        rig.scan(true)
        rig.scan(false)
        #expect(rig.radio.calls.filter { if case .scanning = $0 { return true } else { return false } } == [
            .scanning(true, allowDuplicates: true), .scanning(false, allowDuplicates: false),
        ])
    }

    // MARK: Connecting

    @Test func aConnectToAHeardPeerGivesALinkWithItsAddress() {
        let rig = BridgeRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(3)))
        let events = rig.command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key)))
        let complete = events.first { $0.subevent == 0x01 }
        #expect(complete?.parameters[1] == 0)
        #expect(Array(complete?.parameters[6..<12] ?? []) == BridgeRig.address(of: box.key).bytes)
        #expect(rig.radio.calls.contains(.connect(box.key)))
        #expect(rig.bridge.linkCount == 1)
        #expect(rig.bridge.counters.linksEndedByRadio == 0)
    }

    @Test func aPeerThatWasNeverHeardIsLearnedByAScanThatAsksForNoDuplicates() {
        let rig = BridgeRig()
        let box = ScriptedPeripheral.box(key: BridgeRig.key(4))
        rig.add(box, heard: false)
        let address = BridgeRig.address(of: box.key)
        // The guest connects by the accept list to an address the bridge has no key for.
        rig.command(0x2011, BluetoothRig.acceptEntry(address))
        let events = rig.command(0x200d, BluetoothRig.createConnection(peer: HciAddress(type: 0, bytes: []), policy: 1))
        #expect(events.first { $0.isStatus }?.status == 0)
        // The bridge cannot connect an address it does not know: it scans to learn the key, with no
        // duplicates, connects once the peer is heard, and the scan that only learned stops.
        let scans = rig.radio.calls.filter { if case .scanning = $0 { return true } else { return false } }
        #expect(scans == [.scanning(true, allowDuplicates: false), .scanning(false, allowDuplicates: false)])
        #expect(rig.radio.calls.contains(.connect(box.key)))
        #expect(events.compactMap(BridgeRig.connectionHandle).count == 1)
        #expect(rig.radio.scanning == false)
    }

    @Test func aGuestDisconnectEndsTheRadioLinkAndAnswersLocallyEnded() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(5)))
        let events = rig.command(0x0406, rig.le(link.handle) + [0x13])
        #expect(BridgeRig.disconnections(events).map(\.1) == [0x16])
        #expect(rig.radio.calls.contains(.disconnect(link.key)))
        #expect(rig.bridge.linkCount == 0)
        // The radio's answer to our own disconnect is not a second end.
        #expect(BridgeRig.disconnections(rig.takeEvents()).isEmpty)
    }

    @Test func theRadioEndingALinkIsToldWithTheReasonOfItsError() {
        for (error, reason) in [
            (RadioError?.some(.connectionTimeout), UInt8(0x08)), (.peripheralDisconnected, 0x13), (.connectionFailed, 0x3e),
            (.other, 0x08), (nil, 0x16),
        ] {
            let rig = BridgeRig()
            let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(6)))
            rig.radio.deliverDisconnected(link.key, error)
            rig.settle()
            #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [reason])
            #expect(rig.bridge.linkCount == 0)
        }
    }

    @Test func aRadioConnectFailureIsRetriedAndTheThirdEndsTheProcedure() {
        let rig = BridgeRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(10)))
        rig.radio.failing[box.key] = .connectionFailed
        rig.command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key)))
        rig.advance(milliseconds: 1000)
        rig.advance(milliseconds: 2000)
        let complete = rig.takeEvents().first { $0.subevent == 0x01 }
        #expect(complete?.parameters[1] == 0x3e)
        #expect(rig.radio.calls.filter { $0 == .connect(box.key) }.count == 3)
    }

    @Test func aCancelBetweenTheRadiosConnectAndTheControllerBeingToldEndsTheRadioLink() {
        let rig = BridgeRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(13)))
        rig.radio.silent.insert(box.key)
        rig.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key))))
        // The radio connects; before the posted work tells the controller, the guest cancels.
        rig.radio.deliverConnected(box.key)
        rig.send(.command(opcode: 0x200e, parameters: []))
        rig.settle()
        #expect(rig.takeEvents().compactMap(BridgeRig.connectionHandle).isEmpty)
        #expect(rig.radio.calls.contains(.disconnect(box.key)))
        #expect(rig.bridge.linkCount == 0)
    }

    @Test func aResetDropsTheLinksTheAttemptsAndTheScan() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(11)))
        rig.scan(true)
        rig.command(0x0c03)
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.bridge.peerCount == 1)
        #expect(rig.radio.calls.contains(.disconnect(link.key)))
        #expect(rig.radio.scanning == false)
    }

    @Test func thePeersSurviveAResetAndTheGuestsOpenAndClosedAndGoWhenTheStreamChanges() {
        let rig = BridgeRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(12)))
        #expect(rig.bridge.peerCount == 1)
        rig.command(0x0c03)
        rig.send(.control(.closed, body: []))
        rig.settle()
        rig.send(.control(.open, body: []))
        rig.settle()
        #expect(rig.bridge.peerCount == 1)
        // The guest connects to the peer without the radio having said anything of it since (its stack sets its masks again).
        rig.command(0x0c01, HciEvents.le64(.max))
        rig.command(0x2001, HciEvents.le64(.max))
        let events = rig.command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key)))
        #expect(events.compactMap(BridgeRig.connectionHandle).count == 1)
        // The stream changes: the owner tells the bridge, and what it kept of the peers goes.
        rig.controller.streamClosed()
        rig.bridge.streamChanged()
        #expect(rig.bridge.peerCount == 0)
        rig.reopen()
        #expect(rig.bridge.peerCount == 0)
        #expect(!rig.bridge.connect(BridgeRig.address(of: box.key), attempt: HciConnectAttempt(raw: 9_000)))
    }

    @Test func theLinkLimitIsFourAndAFifthStaysPending() {
        let rig = BridgeRig()
        var handles: [UInt16] = []
        for number in 0..<4 { handles.append(rig.link(ScriptedPeripheral.box(key: BridgeRig.key(UInt8(20 + number)))).handle) }
        #expect(Set(handles).count == 4)
        let fifth = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(30)))
        let events = rig.command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: fifth.key)))
        #expect(events.contains { $0.isStatus && $0.status == 0 })
        #expect(!rig.radio.calls.contains(.connect(fifth.key)))
        // A link ends: the pending connect is made.
        rig.command(0x0406, rig.le(handles[0]) + [0x13])
        #expect(rig.radio.calls.contains(.connect(fifth.key)))
    }

    // MARK: L2CAP, signaling and pairing

    @Test func theGuestsPairingIsRefusedAndNothingChangesOnTheLink() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(40)))
        // Pairing Request: IO capability, OOB, auth req, max key size, key distribution.
        rig.sendPDU(link.handle, channel: L2capChannel.smp, [0x01, 0x03, 0x00, 0x09, 0x10, 0x03, 0x03])
        #expect(rig.take(link.handle, channel: L2capChannel.smp) == [[0x05, 0x05]])
        // One within 100 ms of the answer is not answered; one after that is.
        rig.sendPDU(link.handle, channel: L2capChannel.smp, [0x01, 0x03, 0x00, 0x09, 0x10, 0x03, 0x03])
        #expect(rig.take(link.handle, channel: L2capChannel.smp).isEmpty)
        rig.advance(milliseconds: 100)
        rig.sendPDU(link.handle, channel: L2capChannel.smp, [0x01, 0x03, 0x00, 0x09, 0x10, 0x03, 0x03])
        #expect(rig.take(link.handle, channel: L2capChannel.smp).count == 1)
        #expect(rig.bridge.counters.pairingRefusalsSuppressed == 1)
        // And the start of encryption has no key.
        let encrypt = rig.command(0x2019, rig.le(link.handle) + [UInt8](repeating: 0, count: 8 + 2 + 16))
        #expect(encrypt.first { $0.isStatus }?.status == 0x0c)
        #expect(rig.bridge.counters.pairingRefused == 2)
        #expect(rig.bridge.linkCount == 1)
    }

    @Test func theSignalingChannelRefusesAChannelAndRejectsWhatItDoesNotKnow() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(41)))
        rig.sendPDU(link.handle, channel: L2capChannel.signaling, [0x14, 3, 10, 0, 0x25, 0, 0x40, 0, 23, 0, 23, 0, 1, 0])
        rig.sendPDU(link.handle, channel: L2capChannel.signaling, [0x12, 4, 8, 0, 6, 0, 12, 0, 0, 0, 100, 0])
        rig.sendPDU(link.handle, channel: L2capChannel.signaling, [0x06, 5, 4, 0, 0x40, 0, 0x41, 0])
        rig.sendPDU(link.handle, channel: L2capChannel.signaling, [0x08, 6, 0, 0])
        let answers = rig.take(link.handle, channel: L2capChannel.signaling)
        #expect(answers.map { $0[0] } == [0x15, 0x13, 0x01, 0x01])
        #expect(answers[0].suffix(2) == [0x02, 0x00])
        #expect(Array(answers[2][4..<6]) == [0x02, 0x00])
        #expect(Array(answers[3][4..<6]) == [0x00, 0x00])
    }

    @Test func aChannelTheBridgeDoesNotServeIsDroppedAndThirtyTwoDropsInAMinuteEndTheLink() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(42)))
        for _ in 0..<31 { rig.sendPDU(link.handle, channel: 0x0040, [1, 2, 3]) }
        #expect(rig.bridge.linkCount == 1)
        #expect(rig.bridge.counters.l2capDrops == 31)
        rig.sendPDU(link.handle, channel: 0x0040, [1, 2, 3])
        #expect(rig.bridge.linkCount == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).contains { $0.1 == 0x08 })
        #expect(rig.radio.calls.contains(.disconnect(link.key)))
        #expect(rig.bridge.counters.linksEndedByViolation == 1)
    }

    @Test func dropsSpreadOverMoreThanAMinuteDoNotEndTheLink() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(43)))
        for _ in 0..<40 {
            rig.sendPDU(link.handle, channel: 0x0040, [1])
            rig.advance(milliseconds: 2000)
        }
        #expect(rig.bridge.linkCount == 1)
        #expect(rig.bridge.counters.l2capDrops == 40)
    }

    @Test func aPDUOverTheBoundOfItsChannelIsDroppedWithoutBeingBuffered() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(44)))
        rig.sendPDU(link.handle, channel: L2capChannel.smp, [UInt8](repeating: 1, count: 66), fragment: 27)
        #expect(rig.bridge.counters.l2capDrops == 1)
        #expect(rig.take(link.handle, channel: L2capChannel.smp).isEmpty)
        rig.sendPDU(link.handle, channel: L2capChannel.signaling, [UInt8](repeating: 0, count: 65), fragment: 27)
        #expect(rig.bridge.counters.l2capDrops == 2)
        rig.sendPDU(link.handle, channel: L2capChannel.att, [UInt8](repeating: 0x0a, count: 522), fragment: 27)
        #expect(rig.bridge.counters.l2capDrops == 3)
    }

    // MARK: Idle

    @Test func withNoLinkNoScanAndNoProcedureTheBridgeAsksForNoWakeAndHoldsNoTimer() {
        let rig = BridgeRig()
        #expect(rig.bridge.nextDeadline == nil)
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(45)))
        rig.command(0x0406, rig.le(link.handle) + [0x13])
        rig.settle()
        #expect(rig.bridge.nextDeadline == nil)
        rig.scan(true)
        rig.scan(false)
        #expect(rig.bridge.nextDeadline == nil)
        #expect(rig.bridge.linkCount == 0)
    }
}
