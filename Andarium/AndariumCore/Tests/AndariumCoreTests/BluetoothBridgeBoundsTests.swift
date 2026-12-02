// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// The bounds the guest and the radio meet in the bridge, exceeded, and the memory every bound allows at once.
struct BluetoothBridgeBoundsTests {
    typealias Box = BridgeRig.Box

    private func box() -> (rig: BridgeRig, link: BridgeRig.Link, peripheral: ScriptedPeripheral) {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral.box(key: BridgeRig.key(1), name: "Box")
        peripheral.maximumWriteWithoutResponse = 514
        // The value that fills the output notifies and indicates, as the tests that use it ask.
        peripheral.services[0].characteristics[3].properties = 0x32
        return (rig, rig.link(peripheral), peripheral)
    }

    @Test func theBridgesBoundsAreTheNumbersOfTheDesign() {
        let second = BluetoothLimits.nanosecondsPerSecond
        #expect(BluetoothLimits.l2capAttPayload == 521)
        #expect(BluetoothLimits.l2capSignalingPayload == 64)
        #expect(BluetoothLimits.l2capSmpPayload == 65)
        #expect(BluetoothLimits.l2capDropsBeforeDisconnect == 32)
        #expect(BluetoothLimits.l2capDropWindow == 60 * second)
        #expect(BluetoothLimits.controlResponsesQueued == 8)
        #expect(BluetoothLimits.smpRefusalInterval == 100_000_000)
        #expect(BluetoothLimits.attMinimumMTU == 23)
        #expect(BluetoothLimits.attMaximumMTU == 517)
        #expect(BluetoothLimits.attributeValue == 512)
        #expect(BluetoothLimits.attributeHandles == 1024)
        #expect(BluetoothLimits.tableServices == 64)
        #expect(BluetoothLimits.descriptorsPerCharacteristic == 8)
        #expect(BluetoothLimits.deviceNameBytes == 248)
        #expect(BluetoothLimits.queuedAttRequests == 4)
        #expect(BluetoothLimits.attQueueDropsBeforeDisconnect == 16)
        #expect(BluetoothLimits.attQueueDropWindow == 60 * second)
        #expect(BluetoothLimits.readCacheBytes == 64 * 1024)
        #expect(BluetoothLimits.prepareQueueEntries == 64)
        #expect(BluetoothLimits.prepareQueueBytes == 8 * 1024)
        #expect(BluetoothLimits.writeWithoutResponseEntries == 64)
        #expect(BluetoothLimits.writeWithoutResponseBytes == 32 * 1024)
        #expect(BluetoothLimits.notificationEntries == 64)
        #expect(BluetoothLimits.notificationBytes == 32 * 1024)
        #expect(BluetoothLimits.queuedIndications == 32)
        #expect(BluetoothLimits.indicationConfirmation == 30 * second)
        #expect(BluetoothLimits.discoveryTimeout == 20 * second)
        #expect(BluetoothLimits.discoveryFailuresBeforeDisconnect == 2)
        #expect(BluetoothLimits.attTransaction == 30 * second)
        #expect(BluetoothLimits.peerKeys == 256)
        #expect(BluetoothLimits.advertisementListEntries == 64)
        #expect(BluetoothLimits.advertisingData == 31)
    }

    // The bounds, with the test that exceeds each (the rest are in the tests beside them):
    // table (BluetoothAttTableTests), reassembly, drops and pairing (BluetoothL2capTests, BluetoothBridgeLinkTests),
    // MTU, read cache, prepare queue, indications (BluetoothAttServerTests), request queue, transactions, discovery,
    // notifications (BluetoothBridgeSeamTests), peers (BluetoothPeerAddressTests), advertising
    // (BluetoothAdvertisingTests); here the control answers, the values, the write queue and the memory.

    /// A link whose output is full: the guest does not read, and a characteristic that notifies has filled it.
    private func fullOutput() -> (rig: BridgeRig, link: BridgeRig.Link) {
        let (rig, link, peripheral) = box()
        _ = rig.request(link.handle, [0x02, 0x05, 0x02])
        // Subscribe to the characteristic that will fill the output.
        _ = rig.request(link.handle, [0x12] + rig.le(Box.indicateCCCD) + [0x01, 0x00])
        rig.readOutput = false
        for number in 0..<400 {
            rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [UInt8](repeating: 1, count: 500))
            if number % 50 == 49 { rig.settle() }
        }
        rig.settle()
        #expect(rig.controller.counters.aclRefused > 0)
        return (rig, link)
    }

    @Test func aLinkHoldsEightSignalingAnswersWhileTheOutputIsFullAndTheNinthEndsTheLink() {
        let (rig, link) = fullOutput()
        for index in 0..<8 {
            rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 5, payload: [0x08, UInt8(index + 1), 0, 0])))
            rig.advance(milliseconds: 11)
        }
        #expect(rig.bridge.linkCount == 1)
        // An answer is never dropped silently: the ninth request cannot be answered, so the link ends and the guest knows.
        rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 5, payload: [0x08, 9, 0, 0])))
        rig.advance(milliseconds: 11)
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.bridge.counters.linksEndedByViolation == 1)
        #expect(rig.bridge.counters.controlQueueOverflows == 1)
        rig.readOutput = true
        rig.settle()
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
    }

    @Test func aGuestsIndicationsAreConfirmedOrTheLinkEnds() {
        let (rig, link) = fullOutput()
        // The guest's own server indicates to the peer: each one is confirmed, and the confirmations are control answers.
        for _ in 0..<8 {
            rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x1d, 0x03, 0x00, 0x01])))
            rig.advance(milliseconds: 11)
        }
        #expect(rig.bridge.linkCount == 1)
        rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x1d, 0x03, 0x00, 0x01])))
        rig.advance(milliseconds: 11)
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.bridge.counters.controlQueueOverflows == 1)
        #expect(rig.bridge.counters.linksEndedByViolation == 1)
        rig.readOutput = true
        rig.settle()
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
    }

    @Test func aValueLongerThan512BytesIsCutAndCounted() {
        let rig = BridgeRig()
        let characteristic = ScriptedPeripheral.Characteristic(uuid: BluetoothUUID(short: 0x2a99), properties: 0x02, value: [UInt8](repeating: 7, count: 600))
        let peripheral = ScriptedPeripheral(key: BridgeRig.key(2), name: "Long", services: [.init(uuid: BluetoothUUID(short: 0x1234), characteristics: [characteristic])])
        peripheral.maximumWriteWithoutResponse = 514
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x02, 0x05, 0x02])
        #expect(rig.request(link.handle, [0x0a, 0x0c, 0x00])?.count == 1 + 512)
        #expect(rig.request(link.handle, [0x0c, 0x0c, 0x00, 0xfc, 0x01]) == [0x0d] + [UInt8](repeating: 7, count: 4))
        #expect(rig.request(link.handle, [0x0c, 0x0c, 0x00, 0x00, 0x02]) == [0x0d])
        #expect(rig.bridge.counters.valuesCut == 1)
    }

    @Test func atMost64WritesWithoutResponseWaitForTheRadioAndTheRestAreDropped() {
        let (rig, link, peripheral) = box()
        _ = rig.request(link.handle, [0x04, 1, 0, 1, 0])
        peripheral.writeBurst = 1
        rig.radio.silent.insert(peripheral.key)
        // The bridge is driven below the controller's credits, which would stop the guest at 16.
        for number in 0..<70 {
            _ = rig.bridge.sendACL(
                handle: link.handle, boundary: 0, data: L2capChannel.frame(channel: 4, payload: [0x52] + rig.le(Box.noResponse) + [UInt8(number)]))
        }
        rig.settle()
        // The first went to the radio; 64 wait; the other five were dropped and counted.
        #expect(peripheral.received.count == 1)
        #expect(rig.bridge.counters.writesWithoutResponseDropped == 5)
        // They go in order once the radio is ready again.
        peripheral.writeBurst = Int.max
        rig.bridge.radioReadyToWriteWithoutResponse(link.key)
        rig.settle()
        #expect(peripheral.received.map { $0.value[0] } == (0..<65).map { UInt8($0) })
    }

    // MARK: Memory

    private func bigPeripheral(_ number: UInt8) -> ScriptedPeripheral {
        let characteristics = (0..<250).map { index in
            ScriptedPeripheral.Characteristic(
                uuid: BluetoothAttServerTests.custom(UInt8(index & 0xff)), properties: 0x3a, value: [UInt8](repeating: UInt8(index & 0xff), count: 512),
                descriptors: [.init(uuid: BluetoothUUID(short: 0x2902)), .init(uuid: BluetoothUUID(short: 0x2901), value: [1])])
        }
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(number), name: String(repeating: "n", count: 300),
            services: [.init(uuid: BluetoothAttServerTests.boxService, characteristics: characteristics)])
        peripheral.maximumWriteWithoutResponse = 514
        return peripheral
    }

    @Test func everyBoundFullAtOnceStaysUnderTheMemoryCeiling() {
        let rig = BridgeRig()
        // 256 peers heard.
        for number in 0..<300 { rig.bridge.radioAdvertisement(Advertisement(peer: PeerKey(bytes: [UInt8(number & 0xff), UInt8(number >> 8), 9]), localName: "peer")) }
        rig.settle()
        #expect(rig.bridge.peerCount == BluetoothLimits.peerKeys)
        var links: [BridgeRig.Link] = []
        let peripherals = (0..<4).map { bigPeripheral(UInt8(100 + $0)) }
        for peripheral in peripherals { links.append(rig.link(peripheral)) }
        for (link, peripheral) in zip(links, peripherals) {
            _ = rig.request(link.handle, [0x02, 0x05, 0x02])
            // The whole table, and 130 long values read: the cache is full.
            _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
            for index in 0..<130 { _ = rig.request(link.handle, [0x0a] + rig.le(UInt16(0x0c + 4 * index))) }
            // 16 prepared writes of 512 bytes: the prepare queue is full.
            for _ in 0..<16 { _ = rig.request(link.handle, [0x16] + rig.le(0x0c) + rig.le(0) + [UInt8](repeating: 1, count: 512)) }
            // Notifications of one characteristic, indications of another.
            _ = rig.request(link.handle, [0x12] + rig.le(0x0d) + [0x01, 0x00])
            _ = rig.request(link.handle, [0x12] + rig.le(0x11) + [0x02, 0x00])
            _ = peripheral
        }
        rig.readOutput = false
        for (_, peripheral) in zip(links, peripherals) {
            for _ in 0..<100 { rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [UInt8](repeating: 2, count: 514)) }
            for _ in 0..<40 { rig.radio.notify(peripheral.key, service: 0, characteristic: 1, value: [UInt8](repeating: 3, count: 514)) }
        }
        rig.settle()
        let total = rig.controller.memoryUse + rig.bridge.memoryUse
        #expect(total <= BluetoothLimits.memoryCeiling)
        // The accounting counts what is held: the four tables, caches and queues are most of it.
        #expect(rig.bridge.memoryUse > 400 * 1024)
        #expect(rig.bridge.linkCount == 4)
        #expect(rig.closes.isEmpty)
    }
}
