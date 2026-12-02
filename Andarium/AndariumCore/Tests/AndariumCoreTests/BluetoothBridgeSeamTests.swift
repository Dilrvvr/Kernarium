// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// The bridge's seams and its guards: the queue of requests, the radio that does not answer, a changed database, the
/// controller's back-pressure, stale results, and a radio that breaks the contract.
struct BluetoothBridgeSeamTests {
    typealias Box = BridgeRig.Box
    private let hour = 3600 * BluetoothLimits.nanosecondsPerSecond

    private func box() -> (rig: BridgeRig, link: BridgeRig.Link, peripheral: ScriptedPeripheral) {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral.box(key: BridgeRig.key(1), name: "Box")
        return (rig, rig.link(peripheral), peripheral)
    }

    private func error(_ opcode: UInt8, _ handle: UInt16, _ code: UInt8) -> [UInt8] {
        [0x01, opcode, UInt8(handle & 0xff), UInt8(handle >> 8), code]
    }

    private func discover(_ rig: BridgeRig, _ link: BridgeRig.Link) {
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
    }

    private func reads(_ rig: BridgeRig) -> [AttributeID] {
        rig.radio.calls.compactMap { if case .read(_, let id) = $0 { id } else { nil } }
    }

    // MARK: The queue of requests

    @Test func requestsSentAtOnceAreAnsweredOneAtATimeInOrder() {
        let (rig, link, _) = box()
        for handle in [UInt16(3), 5, 3, 2, 5] {
            rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x0a] + rig.le(handle))))
        }
        rig.settle()
        #expect(rig.take(link.handle) == [[0x0b] + Array("Box".utf8), [0x0b, 0, 0], [0x0b] + Array("Box".utf8), [0x0b, 0x02, 0x03, 0x00, 0x00, 0x2a], [0x0b, 0, 0]])
    }

    @Test func oneRequestInServiceAndFourWaitingAreKeptAndTheNextOnesAreDropped() {
        let (rig, link, _) = box()
        discover(rig, link)
        rig.radio.latency = hour
        for _ in 0..<5 { rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable)) }
        #expect(rig.bridge.counters.attRequestsDropped == 0)
        rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable))
        #expect(rig.bridge.counters.attRequestsDropped == 1)
        // The 16th drop in a minute ends the link.
        for _ in 0..<14 { rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable)) }
        #expect(rig.bridge.linkCount == 1)
        rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable))
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.bridge.counters.attRequestsDropped == 16)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
    }

    @Test func dropsOfTheRequestQueueSpreadOverMoreThanAMinuteDoNotEndTheLink() {
        let (rig, link, _) = box()
        discover(rig, link)
        rig.radio.latency = hour
        for _ in 0..<5 { rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable)) }
        // 20 drops, 3 seconds apart; the radio's transaction timeout would end the link at 30 s, so it answers.
        rig.radio.latency = 0
        let read = reads(rig).last!
        rig.bridge.radioValue(link.key, read, .success([1]))
        for _ in 0..<20 {
            rig.advance(milliseconds: 3000)
            for _ in 0..<5 { rig.sendPDU(link.handle, channel: 4, [0x0a, 0x03, 0x00]) }
            #expect(rig.bridge.linkCount == 1)
        }
    }

    @Test func aRadioThatDoesNotAnswerWithin30SecondsEndsTheLink() {
        let (rig, link, _) = box()
        discover(rig, link)
        rig.radio.latency = hour
        rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable))
        rig.advance(milliseconds: 29_000)
        #expect(rig.bridge.linkCount == 1)
        rig.advance(milliseconds: 1_100)
        #expect(rig.bridge.linkCount == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
        #expect(rig.take(link.handle).isEmpty)
        // The link is gone, and with it every timer: nothing waits for the radio's answer to the disconnect.
        #expect(rig.bridge.nextDeadline == nil)
    }

    @Test func aRadioConnectionErrorEndsTheLinkWithItsReasonAndGetsNoResponse() {
        for (failure, reason) in [(RadioError.connectionTimeout, UInt8(0x08)), (.peripheralDisconnected, 0x13), (.connectionFailed, 0x3e)] {
            let (rig, link, _) = box()
            discover(rig, link)
            rig.radio.latency = hour
            rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable))
            rig.bridge.radioValue(link.key, reads(rig).last!, .failure(failure))
            rig.settle()
            #expect(rig.take(link.handle).isEmpty)
            #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [reason])
            #expect(rig.bridge.linkCount == 0)
        }
    }

    @Test func otherRadioErrorsAreAnATTErrorOfTheirOwnOr0x0e() {
        for (failure, code) in [(RadioError.att(0x0f), UInt8(0x0f)), (.att(0), 0x0e), (.other, 0x0e), (.att(0x80), 0x80)] {
            let (rig, link, _) = box()
            discover(rig, link)
            rig.radio.latency = hour
            rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable))
            rig.bridge.radioValue(link.key, reads(rig).last!, .failure(failure))
            rig.settle()
            #expect(rig.take(link.handle) == [error(0x0a, Box.readable, code)])
            #expect(rig.bridge.linkCount == 1)
        }
    }

    @Test func aFailedWriteIsAnErrorOfTheRadiosAndAConnectionErrorEndsTheLink() {
        let (rig, link, _) = box()
        discover(rig, link)
        rig.radio.latency = hour
        rig.sendPDU(link.handle, channel: 4, [0x12] + rig.le(Box.writable) + [1])
        guard case .write(_, let id, _, _)? = rig.radio.calls.last else {
            Issue.record("no write")
            return
        }
        rig.bridge.radioWrote(link.key, id, .att(0x0d))
        rig.settle()
        #expect(rig.take(link.handle) == [error(0x12, Box.writable, 0x0d)])
        rig.sendPDU(link.handle, channel: 4, [0x12] + rig.le(Box.writable) + [1])
        rig.bridge.radioWrote(link.key, id, .peripheralDisconnected)
        rig.settle()
        #expect(rig.bridge.linkCount == 0)
    }

    @Test func aValueFromTheRadioForNothingTheBridgeAskedIsIgnored() {
        let (rig, link, _) = box()
        discover(rig, link)
        rig.bridge.radioValue(link.key, AttributeID(raw: 9999), .success([1]))
        rig.bridge.radioWrote(link.key, AttributeID(raw: 9999), nil)
        rig.bridge.radioNotifyState(link.key, AttributeID(raw: 9999), nil)
        rig.bridge.radioValue(BridgeRig.key(77), AttributeID(raw: 1), .success([1]))
        rig.settle()
        #expect(rig.take(link.handle).isEmpty)
        // The three of the link, which name no attribute of its table, and the one of a peer nobody linked.
        #expect(rig.bridge.counters.radioStale == 4)
    }

    // MARK: Discovery

    @Test func aDiscoveryThatTakesOver20SecondsIsAnErrorAndTheSecondOneEndsTheLink() {
        let (rig, link, _) = box()
        rig.radio.latency = hour
        rig.sendPDU(link.handle, channel: 4, [0x10, 1, 0, 0xff, 0xff, 0x00, 0x28])
        rig.advance(milliseconds: 19_000)
        #expect(rig.take(link.handle).isEmpty)
        rig.advance(milliseconds: 1_100)
        #expect(rig.take(link.handle) == [error(0x10, 0, 0x0e)])
        // The next request tries again.
        rig.sendPDU(link.handle, channel: 4, [0x10, 1, 0, 0xff, 0xff, 0x00, 0x28])
        #expect(rig.radio.calls.filter { $0 == .discover(link.key) }.count == 2)
        rig.advance(milliseconds: 20_100)
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.bridge.counters.discoveryFailures == 2)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
    }

    @Test func aFailedDiscoveryIsTriedOnceMoreAndASecondSuccessResetsTheCount() {
        let (rig, link, _) = box()
        rig.radio.latency = hour
        rig.sendPDU(link.handle, channel: 4, [0x04, 1, 0, 1, 0])
        rig.radio.deliverDiscovered(link.key, .failure(.other))
        rig.settle()
        #expect(rig.take(link.handle) == [error(0x04, 0, 0x0e)])
        rig.radio.latency = 0
        #expect(rig.request(link.handle, [0x04, 1, 0, 1, 0]) == [0x05, 1, 1, 0, 0x00, 0x28])
        #expect(rig.bridge.linkCount == 1)
    }

    @Test func aDiscoveryThatFailsWithAConnectionErrorEndsTheLink() {
        let (rig, link, _) = box()
        rig.radio.latency = hour
        rig.sendPDU(link.handle, channel: 4, [0x04, 1, 0, 1, 0])
        rig.radio.deliverDiscovered(link.key, .failure(.connectionTimeout))
        rig.settle()
        #expect(rig.bridge.linkCount == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
    }

    @Test func aChangedDatabaseIsDiscoveredAgainAndTheGuestIsToldByServiceChanged() {
        let (rig, link, peripheral) = box()
        #expect(rig.request(link.handle, [0x12, 0x09, 0x00, 0x02, 0x00]) == [0x13])
        // 0x19 and 0x1a are free: the box gets another characteristic.
        rig.radio.changeDatabase(link.key) {
            $0[0].characteristics.append(.init(uuid: BluetoothUUID(short: 0x2a99), properties: 0x02, value: [5]))
        }
        rig.settle()
        #expect(rig.radio.calls.filter { $0 == .discover(link.key) }.count == 2)
        let indications = rig.take(link.handle)
        #expect(indications == [[0x1d, 0x08, 0x00, 0x0a, 0x00, 0xff, 0xff]])
        #expect(rig.request(link.handle, [0x0a, 0x1a, 0x00]) == [0x0b, 5])
        #expect(rig.request(link.handle, [0x10, 0x0a, 0x00, 0xff, 0xff, 0x00, 0x28])?[4] == 0x1a)
        // Confirmed, and the next change is told too.
        _ = rig.att(link.handle, [0x1e])
        rig.radio.changeDatabase(link.key) { $0[0].characteristics.removeLast() }
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1d, 0x08, 0x00, 0x0a, 0x00, 0xff, 0xff]])
        _ = peripheral
    }

    @Test func requestsWaitWhileTheDatabaseIsBeingDiscoveredAgain() {
        let (rig, link, _) = box()
        discover(rig, link)
        rig.radio.latency = 200 * BluetoothLimits.nanosecondsPerMillisecond
        rig.radio.changeDatabase(link.key) { $0[0].characteristics.append(.init(uuid: BluetoothUUID(short: 0x2a99), properties: 0x02, value: [5])) }
        rig.sendPDU(link.handle, channel: 4, [0x0a, 0x1a, 0x00])
        #expect(rig.take(link.handle).isEmpty)
        // The discovery answers after 200 ms, and the read it releases after 200 ms more.
        rig.advance(milliseconds: 300)
        #expect(rig.take(link.handle).isEmpty)
        rig.advance(milliseconds: 300)
        #expect(rig.take(link.handle) == [[0x0b, 5]])
    }

    @Test func aSubscriptionOutlivesTheNewDiscoveryOfTheSameDatabase() {
        let rig = BridgeRig()
        let heart = rig.link(ScriptedPeripheral.heartRate(key: BridgeRig.key(4)))
        _ = rig.request(heart.handle, [0x12, 0x0d, 0x00, 0x01, 0x00])
        rig.advance(milliseconds: 250)
        #expect(!rig.take(heart.handle).isEmpty)
        rig.radio.changeDatabase(heart.key) { _ in }
        rig.settle()
        rig.advance(milliseconds: 500)
        let after = rig.take(heart.handle)
        #expect(after.count >= 3)
        #expect(after.allSatisfy { $0[0] == 0x1b })
    }

    // MARK: Back-pressure

    private func loadedHeart() -> (BridgeRig, BridgeRig.Link, ScriptedPeripheral) {
        let rig = BridgeRig()
        let characteristic = ScriptedPeripheral.Characteristic(
            uuid: BluetoothUUID(short: 0x2a37), properties: 0x12, value: [0],
            descriptors: [.init(uuid: BluetoothUUID(short: 0x2902))])
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(5), name: "Fast", services: [.init(uuid: BluetoothUUID(short: 0x180d), characteristics: [characteristic])])
        peripheral.maximumWriteWithoutResponse = 514
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x02, 0x05, 0x02])
        _ = rig.request(link.handle, [0x12, 0x0d, 0x00, 0x01, 0x00])
        return (rig, link, peripheral)
    }

    @Test func aGuestThatDoesNotReadHoldsAtMost128KiBOfDataAndTheBridgeKeepsTheNewest() {
        let (rig, link, peripheral) = loadedHeart()
        rig.readOutput = false
        // 2000 notifications of 500 bytes while the guest reads nothing.
        for number in 0..<2000 {
            var value = [UInt8](repeating: 0, count: 500)
            value[0] = UInt8(number & 0xff)
            value[1] = UInt8((number >> 8) & 0xff)
            rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: value)
            if number % 100 == 99 { rig.settle() }
        }
        rig.settle()
        #expect(rig.controller.outputByteCount <= BluetoothLimits.outboundForLayer)
        #expect(rig.closes.isEmpty)
        #expect(rig.bridge.counters.notificationsDropped > 0)
        // The guest reads: what it gets is in order, and ends with the newest.
        rig.readOutput = true
        rig.settle()
        let values = rig.take(link.handle).filter { $0[0] == 0x1b }.map { Int($0[3]) | Int($0[4]) << 8 }
        #expect(values.last == 1999)
        #expect(zip(values, values.dropFirst()).allSatisfy { $0 < $1 })
        #expect(values.count < 2000)
        #expect(rig.controller.counters.layerReentries == 0)
        #expect(rig.controller.counters.aclRefused > 0)
        #expect(rig.bridge.nextDeadline == nil)
    }

    @Test func aResponseIsNeverDroppedWhileTheGuestIsNotReading() {
        let (rig, link, peripheral) = loadedHeart()
        rig.readOutput = false
        // The notifications are pumped to the controller as they come: a link keeps at most 32 KiB of them for itself,
        // so only what the controller took in the meantime can fill its 128 KiB.
        for number in 0..<600 {
            rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [UInt8](repeating: UInt8(number & 0xff), count: 500))
            if number % 50 == 49 { rig.settle() }
        }
        rig.settle()
        // The output is full and the controller has refused: a response now is one that has to wait.
        #expect(rig.controller.counters.aclRefused > 0)
        // A request while the output is full: its response waits behind what is queued, and comes.
        rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x0a, 0x03, 0x00])))
        rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 6, payload: [0x01, 3, 0, 9, 16, 3, 3])))
        rig.settle()
        rig.readOutput = true
        rig.settle()
        #expect(rig.take(link.handle).contains([0x0b] + Array("Fast".utf8)))
        #expect(rig.take(link.handle, channel: L2capChannel.smp) == [[0x05, 0x05]])
        #expect(rig.closes.isEmpty)
    }

    @Test func theScriptedPeripheralKeepsABoundedHistoryOfTheWritesItReceived() {
        let (rig, link, peripheral) = box()
        discover(rig, link)
        for number in 0..<3000 {
            rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x52] + rig.le(Box.noResponse) + [UInt8(number & 0xff)])))
            if number % 8 == 7 { rig.advance(milliseconds: 20) }
        }
        rig.advance(milliseconds: 100)
        #expect(peripheral.received.count <= 2 * ScriptedPeripheral.historyLimit)
        // What stays is the latest, in order.
        #expect(peripheral.received.last?.value == [UInt8(2999 & 0xff)])
    }

    @Test func theScriptedRadioKeepsBoundedOperationHistoriesWhateverTheTestClears() {
        let rig = BridgeRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(40)))
        for number in 0..<(4 * ScriptedRadio.historyLimit) {
            rig.radio.clearCalls()
            rig.radio.connect(box.key, RadioOperation(raw: UInt64(2 * number + 1)))
            rig.radio.discover(box.key, RadioOperation(raw: UInt64(2 * number + 2)))
        }
        #expect(rig.radio.connectOperations(box.key).count <= 2 * ScriptedRadio.historyLimit)
        // What stays is the latest, in order.
        #expect(rig.radio.lastConnectOperation(box.key)?.raw == UInt64(2 * (4 * ScriptedRadio.historyLimit - 1) + 1))
        #expect(rig.radio.lastDiscoveryOperation(box.key)?.raw == UInt64(2 * (4 * ScriptedRadio.historyLimit - 1) + 2))
        #expect(rig.radio.discoveryOperationCount(box.key) <= 2 * ScriptedRadio.historyLimit)
    }

    @Test func theBridgeOffersWhatWasRefusedOnlyFromOutsideTheControllersCalls() {
        let (rig, link, peripheral) = loadedHeart()
        rig.readOutput = false
        for number in 0..<400 { rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [UInt8](repeating: UInt8(number & 0xff), count: 500)) }
        rig.settle()
        // Read a little at a time, so room comes back again and again.
        for _ in 0..<50 {
            let bytes = rig.controller.peekOutput(maxBytes: 20_000)
            rig.controller.consumeOutput(bytes.count)
            rig.settle()
        }
        rig.readOutput = true
        rig.settle()
        #expect(rig.controller.counters.layerReentries == 0)
        _ = link
    }

    // MARK: Stale results and a radio that breaks the contract

    @Test func aConnectThatSucceedsAfterAResetIsNotReportedAndDrawsNoCall() {
        let rig = BridgeRig()
        let peripheral = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(6)))
        rig.radio.silent.insert(peripheral.key)
        rig.command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: peripheral.key)))
        rig.command(0x0c03)
        rig.radio.answerConnect(peripheral.key, success: true)
        rig.settle()
        #expect(rig.takeEvents().compactMap(BridgeRig.connectionHandle).isEmpty)
        #expect(rig.bridge.linkCount == 0)
        // The Reset cancelled the connect; the late success is counted, and the radio is asked nothing more.
        #expect(rig.radio.calls.contains(.cancelConnect(peripheral.key)))
        #expect(!rig.radio.calls.contains(.disconnect(peripheral.key)))
        #expect(rig.bridge.counters.radioStale == 1)
    }

    @Test func aPeerThatLeftBeforeTheControllerWasToldFailsTheAttemptAndIsTriedAgain() {
        let rig = BridgeRig()
        let peripheral = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(7)))
        rig.radio.silent.insert(peripheral.key)
        rig.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: BridgeRig.address(of: peripheral.key))))
        // The radio connects and loses the peer before the posted work runs.
        rig.radio.deliverConnected(peripheral.key)
        rig.radio.deliverDisconnected(peripheral.key, .connectionTimeout)
        rig.settle()
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.takeEvents().compactMap(BridgeRig.connectionHandle).isEmpty)
        // The attempt counted as failed: the retry comes after a second.
        rig.radio.silent.remove(peripheral.key)
        rig.advance(milliseconds: 1100)
        #expect(rig.radio.calls.filter { $0 == .connect(peripheral.key) }.count == 2)
        #expect(rig.bridge.linkCount == 1)
    }

    @Test func aRadioThatAnswersFromInsideItsCallsBreaksNothing() {
        let rig = BridgeRig()
        rig.radio.deliverInline = true
        let peripheral = ScriptedPeripheral.box(key: BridgeRig.key(8))
        let link = rig.link(peripheral)
        #expect(rig.request(link.handle, [0x0a, 0x03, 0x00]) == [0x0b] + Array("Box".utf8))
        #expect(rig.request(link.handle, [0x0a] + rig.le(Box.readable))?.count == 23)
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.writable) + [1, 2]) == [0x13])
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.indicateCCCD) + [2, 0]) == [0x13])
        _ = rig.command(0x0406, rig.le(link.handle) + [0x13])
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.controller.counters.layerReentries == 0)
        #expect(rig.closes.isEmpty)
    }

    @Test func aPowerLossEndsTheLinksAndTheRadioIsAskedAgainWhenItIsOn() {
        let (rig, link, _) = box()
        rig.scan(true)
        rig.bridge.radioPower(.off)
        rig.settle()
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
        #expect(rig.bridge.linkCount == 0)
        rig.radio.clearCalls()
        rig.bridge.radioPower(.on)
        rig.settle()
        #expect(rig.radio.calls.contains(.scanning(true, allowDuplicates: true)))
        _ = link
    }
}

// MARK: Work started from the pump

extension BluetoothBridgeSeamTests {
    @Test func aRadioThatDisconnectsFromInsideAQueryOfWorkStartedByThePumpIsHeardAfterTheCallReturns() {
        let (rig, link, _) = box()
        discover(rig, link)
        rig.radio.latency = 100 * BluetoothLimits.nanosecondsPerMillisecond
        // A read is served by the radio and a write request waits behind it; when the read's response is taken,
        // the pump starts the write, which asks the radio how much it writes at once.
        rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable))
        rig.sendPDU(link.handle, channel: 4, [0x12] + rig.le(Box.writable) + [1])
        var linksSeenInsideTheQuery: Int?
        let peer = link.key
        rig.radio.onMaximumWriteLength = { [unowned rig] _ in
            rig.radio.onMaximumWriteLength = nil
            rig.radio.deliverDisconnected(peer, .connectionTimeout)
            linksSeenInsideTheQuery = rig.bridge.linkCount
        }
        rig.advance(milliseconds: 300)
        // The event was said from inside the bridge's own call: it waited until the call returned, then ended the link.
        #expect(linksSeenInsideTheQuery == 1)
        #expect(rig.bridge.linkCount == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
        // The link was gone for the radio from the moment it said so: the write the pump went on to start never reached it.
        #expect(!rig.radio.calls.contains { if case .write = $0 { true } else { false } })
        #expect(!rig.radio.calls.contains(.disconnect(link.key)))
    }
}
