// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// The peer's database changes while the guest is subscribed or in the middle of a request. A subscription
/// follows its characteristic (service UUID, characteristic UUID, ordinal among equals) and nothing else, work
/// begun against the old table is retired, and the Service Changed indication is not lost on the way.
struct BluetoothBridgeDatabaseChangeTests {
    private typealias Box = BridgeRig.Box
    private let second = BluetoothLimits.nanosecondsPerSecond

    /// Characteristics that notify (or indicate), each with a Client Characteristic Configuration the peer lists.
    private func characteristics(_ count: Int, base: UInt16, properties: UInt8 = 0x10) -> [ScriptedPeripheral.Characteristic] {
        (0..<count).map { index in
            ScriptedPeripheral.Characteristic(
                uuid: BluetoothUUID(short: base + UInt16(index)), properties: properties, value: [0],
                descriptors: [ScriptedPeripheral.Descriptor(uuid: BluetoothUUID(short: 0x2902))])
        }
    }

    private func subscribe(_ rig: BridgeRig, _ link: BridgeRig.Link, cccd: UInt16, mode: UInt8 = 1) {
        #expect(rig.request(link.handle, [0x12] + rig.le(cccd) + [mode, 0x00]) == [0x13])
    }

    private func cccd(_ rig: BridgeRig, _ link: BridgeRig.Link, _ handle: UInt16) -> [UInt8]? {
        rig.request(link.handle, [0x0a] + rig.le(handle))
    }

    private func discoveries(_ rig: BridgeRig, _ key: PeerKey) -> Int { rig.radio.calls.filter { $0 == .discover(key) }.count }

    private func setNotifies(_ rig: BridgeRig, on: Bool) -> [AttributeID] {
        rig.radio.calls.compactMap { call in
            if case .setNotify(_, let id, let wanted) = call, wanted == on { return id }
            return nil
        }
    }

    // MARK: Subscriptions follow their characteristic

    @Test func aSubscriptionStaysWithItsCharacteristicWhenAServiceIsInsertedBeforeIt() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(1), name: "Shift",
            services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: characteristics(1, base: 0x3001))])
        let link = rig.link(peripheral)
        // 0x0a service, 0x0b declaration, 0x0c value, 0x0d configuration.
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        subscribe(rig, link, cccd: 0x0d)
        rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [0xc1])
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1b, 0x0c, 0x00, 0xc1]])
        rig.radio.clearCalls()
        // The peer puts another service ahead of it: the first one's handles move to 0x0e..0x11.
        rig.radio.changeDatabase(peripheral.key) {
            $0.insert(.init(uuid: BluetoothUUID(short: 0x2222), characteristics: characteristics(1, base: 0x3002)), at: 0)
        }
        rig.settle()
        #expect(setNotifies(rig, on: true).count == 1)
        // What was written to 0x0d belongs to the characteristic that is now at 0x10, and 0x0d reads as nothing written.
        #expect(cccd(rig, link, 0x0d) == [0x0b, 0, 0])
        #expect(cccd(rig, link, 0x11) == [0x0b, 1, 0])
        _ = rig.take(link.handle)
        let unsubscribed = rig.bridge.counters.valuesUnsubscribed
        rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [0xc0])
        rig.radio.notify(peripheral.key, service: 1, characteristic: 0, value: [0xc1])
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1b, 0x10, 0x00, 0xc1]])
        #expect(rig.bridge.counters.valuesUnsubscribed == unsubscribed + 1)
    }

    @Test func aSubscriptionDoesNotFollowTheHandleWhenTwoCharacteristicsSwapPlaces() {
        let rig = BridgeRig()
        let both = characteristics(2, base: 0x3001)
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(2), name: "Swap", services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: both)])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        // The first characteristic (value 0x0c, configuration 0x0d) is the one the guest subscribes to.
        subscribe(rig, link, cccd: 0x0d)
        rig.radio.changeDatabase(peripheral.key) { $0[0].characteristics.reverse() }
        rig.settle()
        #expect(cccd(rig, link, 0x0d) == [0x0b, 0, 0])
        #expect(cccd(rig, link, 0x10) == [0x0b, 1, 0])
        _ = rig.take(link.handle)
        // 0x3001 is now second, at 0x0f; 0x3002 is first, at 0x0c.
        rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [0xb2])
        rig.radio.notify(peripheral.key, service: 0, characteristic: 1, value: [0xb1])
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1b, 0x0f, 0x00, 0xb1]])
    }

    @Test func aSubscriptionOfACharacteristicThatWentIsEndedAtTheRadioAndMovesToNoOther() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(3), name: "Gone",
            services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: characteristics(2, base: 0x3001))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        subscribe(rig, link, cccd: 0x0d)
        let subscribed = setNotifies(rig, on: true)
        #expect(subscribed.count == 1)
        rig.radio.clearCalls()
        // The characteristic the guest subscribed to is removed: the other one is now at its handles.
        rig.radio.changeDatabase(peripheral.key) { $0[0].characteristics.removeFirst() }
        rig.settle()
        #expect(setNotifies(rig, on: true).isEmpty)
        #expect(setNotifies(rig, on: false) == subscribed)
        #expect(cccd(rig, link, 0x0d) == [0x0b, 0, 0])
        _ = rig.take(link.handle)
        rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [0xb2])
        rig.settle()
        #expect(rig.take(link.handle).isEmpty)
    }

    @Test func aSubscriptionIsNotCarriedToACharacteristicThatNoLongerNotifies() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(4), name: "Quiet",
            services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: characteristics(1, base: 0x3001))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        subscribe(rig, link, cccd: 0x0d)
        rig.radio.clearCalls()
        rig.radio.changeDatabase(peripheral.key) { $0[0].characteristics[0].properties = 0x02 }
        rig.settle()
        #expect(setNotifies(rig, on: true).isEmpty)
        #expect(setNotifies(rig, on: false).count == 1)
        #expect(cccd(rig, link, 0x0d) == [0x0b, 0, 0])
    }

    // MARK: Restores

    @Test func restoresAreIssuedThirtyTwoAtATimeAndEachIsCommittedOnItsOwnSuccess() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(5), name: "Many",
            services: [.init(uuid: BluetoothUUID(short: 0x1234), characteristics: characteristics(40, base: 0x3000))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        for index in 0..<40 { subscribe(rig, link, cccd: UInt16(0x0d + 3 * index)) }
        #expect(BluetoothLimits.radioOperationsPerLink == 32)
        #expect(BluetoothLimits.notifyOperationsPerLink == BluetoothLimits.radioOperationsPerLink - 1)
        rig.radio.clearCalls()
        rig.radio.latency = second
        rig.radio.changeDatabase(peripheral.key) { _ in }
        // The rediscovery answers after a second; the restores it starts answer a second after each is asked.
        rig.advance(milliseconds: 1_001)
        #expect(setNotifies(rig, on: true).count == BluetoothLimits.notifyOperationsPerLink)
        rig.advance(milliseconds: 1_000)
        #expect(setNotifies(rig, on: true).count == 40)
        rig.advance(milliseconds: 1_000)
        rig.radio.latency = 0
        for index in [0, 31, 32, 39] { #expect(cccd(rig, link, UInt16(0x0d + 3 * index)) == [0x0b, 1, 0]) }
        _ = rig.take(link.handle)
        rig.radio.notify(peripheral.key, service: 0, characteristic: 39, value: [0x39])
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1b, 0x0c + 3 * 39, 0x00, 0x39]])
    }

    @Test func aRestoreThatFailsReadsZeroAndTheGuestsNextEnableReachesTheRadio() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(6), name: "Fail",
            services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: characteristics(1, base: 0x3001))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        subscribe(rig, link, cccd: 0x0d)
        rig.radio.notifyFailure = .other
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.settle()
        rig.radio.notifyFailure = nil
        // No request of the guest was in progress: the failure is not lost, the configuration reads what is true.
        #expect(cccd(rig, link, 0x0d) == [0x0b, 0, 0])
        rig.radio.clearCalls()
        subscribe(rig, link, cccd: 0x0d)
        #expect(setNotifies(rig, on: true).count == 1)
        _ = rig.take(link.handle)
        rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [0x11])
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1b, 0x0c, 0x00, 0x11]])
    }

    @Test func aDatabaseChangeDuringTheRestoresKeepsTheirSlotsAndRestoresAgainWhenTheyAnswer() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(7), name: "Twice",
            services: [.init(uuid: BluetoothUUID(short: 0x1234), characteristics: characteristics(40, base: 0x3000))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        for index in 0..<40 { subscribe(rig, link, cccd: UInt16(0x0d + 3 * index)) }
        rig.radio.clearCalls()
        rig.radio.latency = second
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.advance(milliseconds: 1_001)
        let places = BluetoothLimits.notifyOperationsPerLink
        #expect(setNotifies(rig, on: true).count == places)
        // It changes again while the first ones are out: they are retired, and their slots stay taken. Every operation
        // the link has out counts, the discovery that this change starts among them.
        rig.radio.latency = 500 * BluetoothLimits.nanosecondsPerMillisecond
        rig.radio.changeDatabase(peripheral.key) { _ in }
        #expect(discoveries(rig, peripheral.key) == 2)
        #expect(setNotifies(rig, on: true).count + 1 <= BluetoothLimits.radioOperationsPerLink)
        rig.advance(milliseconds: 600)
        #expect(setNotifies(rig, on: true).count == places)
        // Each answer frees its slot, and the table that stands now is restored, a few at a time.
        rig.advance(milliseconds: 500)
        #expect(setNotifies(rig, on: true).count == 2 * places)
        rig.radio.latency = 0
        rig.advance(milliseconds: 3_000)
        for index in [0, 31, 32, 39] { #expect(cccd(rig, link, UInt16(0x0d + 3 * index)) == [0x0b, 1, 0]) }
        #expect(setNotifies(rig, on: true).count == places + 40)
        #expect(setNotifies(rig, on: false).isEmpty)
    }

    @Test func theEndsTheFirstRebuildQueuedSurviveASecondRebuild() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(13), name: "Ends",
            services: [.init(uuid: BluetoothUUID(short: 0x1234), characteristics: characteristics(33, base: 0x3000))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        for index in 0..<33 { subscribe(rig, link, cccd: UInt16(0x0d + 3 * index)) }
        rig.radio.clearCalls()
        rig.radio.latency = second
        // The peer drops every characteristic: thirty-three subscriptions to end, a few at a time.
        rig.radio.changeDatabase(peripheral.key) { $0[0].characteristics.removeAll() }
        rig.advance(milliseconds: 1_001)
        #expect(setNotifies(rig, on: false).count == BluetoothLimits.notifyOperationsPerLink)
        // The database changes again, and is read again, before the first thirty-two have answered: the one
        // waiting is not forgotten.
        rig.radio.latency = 400 * BluetoothLimits.nanosecondsPerMillisecond
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.advance(milliseconds: 500)
        #expect(setNotifies(rig, on: false).count == BluetoothLimits.notifyOperationsPerLink)
        rig.advance(milliseconds: 5_000)
        #expect(setNotifies(rig, on: false).count == 33)
        #expect(setNotifies(rig, on: true).isEmpty)
    }

    @Test func anEnableStillOutAtTwoRebuildsIsEndedWhenItsCharacteristicsAreGone() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(22), name: "Leak",
            services: [.init(uuid: BluetoothUUID(short: 0x1234), characteristics: characteristics(40, base: 0x3000))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        for index in 0..<40 { subscribe(rig, link, cccd: UInt16(0x0d + 3 * index)) }
        rig.radio.clearCalls()
        // The rediscovery answers after half a second; the restores it starts answer after ten.
        let half = 500 * BluetoothLimits.nanosecondsPerMillisecond
        rig.radio.latency = half
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.radio.latency = 10 * second
        rig.advance(milliseconds: 600)
        let enabled = setNotifies(rig, on: true)
        #expect(enabled.count == BluetoothLimits.notifyOperationsPerLink)
        // The database changes again with the same characteristics, and then they go, before any answer.
        rig.radio.latency = half
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.advance(milliseconds: 600)
        rig.radio.changeDatabase(peripheral.key) { $0[0].characteristics.removeAll() }
        rig.advance(milliseconds: 600)
        rig.radio.latency = 0
        rig.advance(milliseconds: 30_000)
        // Every enable that was out has its disable, once it has answered.
        #expect(Set(enabled).isSubset(of: Set(setNotifies(rig, on: false))))
        #expect(rig.bridge.linkCount == 1)
    }

    @Test func aGuestRequestARebuildRetiredKeepsItsPlaceUntilTheRadioAnswersIt() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(25), name: "Held",
            services: [.init(uuid: BluetoothUUID(short: 0x1234), characteristics: characteristics(40, base: 0x3000, properties: 0x12))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        for index in 0..<40 { subscribe(rig, link, cccd: UInt16(0x0d + 3 * index)) }
        let half = 500 * BluetoothLimits.nanosecondsPerMillisecond
        let tenth = 100 * BluetoothLimits.nanosecondsPerMillisecond
        let retired: [UInt8] = [0x01, 0x0a, 0x0c, 0x00, 0x0e]
        // The guest reads and the peer holds the answer for a minute; the database changes, and the restores answer.
        rig.radio.latency = 60 * second
        rig.sendPDU(link.handle, channel: L2capChannel.att, [0x0a, 0x0c, 0x00])
        rig.radio.latency = half
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.radio.latency = tenth
        rig.advance(milliseconds: 600)
        #expect(rig.take(link.handle) == [retired])
        // The clock jumps, so each step lets one round of answers through: the rest of the restores follow.
        for _ in 0..<5 { rig.advance(milliseconds: 150) }
        #expect(rig.radio.operationsOut == 1)
        // A second read is held the same way and retired by a second change: the restores that follow are out for ten
        // seconds, with the places of the two held reads taken.
        rig.radio.latency = 60 * second
        rig.sendPDU(link.handle, channel: L2capChannel.att, [0x0a, 0x0c, 0x00])
        rig.radio.latency = half
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.radio.latency = 10 * second
        rig.advance(milliseconds: 600)
        #expect(rig.take(link.handle) == [retired])
        #expect(rig.radio.operationsOut == BluetoothLimits.notifyOperationsPerLink)
        // A third change while all that is out: its discovery is asked at once, in the place that was kept for it.
        rig.radio.latency = half
        rig.radio.changeDatabase(peripheral.key) { _ in }
        #expect(rig.radio.operationsOut == BluetoothLimits.radioOperationsPerLink)
        // The answers come, the held reads' late answers among them: each frees its place, and what waited goes on.
        rig.radio.latency = 0
        rig.advance(milliseconds: 120_000)
        #expect(rig.radio.peakOperationsOut <= BluetoothLimits.radioOperationsPerLink)
        #expect(rig.radio.operationsOut == 0)
        #expect(rig.bridge.linkCount == 1)
        for index in [0, 29, 30, 39] { #expect(cccd(rig, link, UInt16(0x0d + 3 * index)) == [0x0b, 1, 0]) }
    }

    @Test func aRediscoveryThatWaitsBehindTheReadInServiceIsAskedWhenThatReadAnswers() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(26), name: "Behind",
            services: [.init(uuid: BluetoothUUID(short: 0x1234), characteristics: characteristics(1, base: 0x3000, properties: 0x12))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        // Thirty-one reads are each retired by a change of the database: the radio holds their answers, and each holds
        // its place among the link's radio operations until it answers.
        let places = BluetoothLimits.radioOperationsPerLink - 1
        for _ in 0..<places {
            rig.radio.latency = 600 * second
            rig.sendPDU(link.handle, channel: L2capChannel.att, [0x0a, 0x0c, 0x00])
            rig.radio.latency = 0
            rig.radio.changeDatabase(peripheral.key) { _ in }
            rig.settle()
            #expect(rig.take(link.handle) == [[0x01, 0x0a, 0x0c, 0x00, 0x0e]])
        }
        #expect(rig.radio.operationsOut == places)
        // The guest reads again, and the radio takes five seconds to answer: the read in service is the thirty-second.
        rig.radio.latency = 5 * second
        rig.sendPDU(link.handle, channel: L2capChannel.att, [0x0a, 0x0c, 0x00])
        #expect(rig.radio.operationsOut == BluetoothLimits.radioOperationsPerLink)
        // The database changes: no place is free for the rediscovery, so it waits.
        rig.radio.latency = 0
        rig.radio.clearCalls()
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.advance(milliseconds: 1_000)
        #expect(discoveries(rig, peripheral.key) == 0)
        // The read answers, with no subscription change and no retired answer (those come in ten minutes): its place is
        // free, and the rediscovery is asked.
        rig.advance(milliseconds: 4_100)
        #expect(rig.take(link.handle).first?.first == 0x0b)
        #expect(discoveries(rig, peripheral.key) == 1)
        #expect(rig.radio.peakOperationsOut <= BluetoothLimits.radioOperationsPerLink)
        // Its answer rebuilds the table, and the guest's next request is served.
        rig.advance(milliseconds: 1_000)
        #expect(rig.request(link.handle, [0x0a, 0x0c, 0x00])?.first == 0x0b)
        rig.radio.latency = 0
        rig.advance(milliseconds: 700_000)
        #expect(rig.radio.operationsOut == 0)
        #expect(rig.bridge.linkCount == 1)
    }

    @Test func theLateErrorOfARetiredRestoreDoesNotEndTheLinkOfTheTableThatStands() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(23), name: "Late",
            services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: characteristics(1, base: 0x3001))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        subscribe(rig, link, cccd: 0x0d)
        rig.radio.clearCalls()
        // The first restore is out for ten seconds, and fails with a timeout.
        rig.radio.latency = 500 * BluetoothLimits.nanosecondsPerMillisecond
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.radio.latency = 10 * second
        rig.radio.notifyFailure = .connectionTimeout
        rig.advance(milliseconds: 600)
        #expect(setNotifies(rig, on: true).count == 1)
        // The database changes again: the restore of the table that stands succeeds at once.
        rig.radio.notifyFailure = nil
        rig.radio.latency = 0
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.settle()
        #expect(setNotifies(rig, on: true).count == 2)
        // The retired restore answers, with its error: its place is free, and the link stands.
        rig.advance(milliseconds: 15_000)
        #expect(rig.bridge.linkCount == 1)
        #expect(cccd(rig, link, 0x0d) == [0x0b, 1, 0])
    }

    @Test func aValueForACharacteristicWhoseRestoreHasNotSucceededIsNotDelivered() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(14), name: "Early",
            services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: characteristics(1, base: 0x3001))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        subscribe(rig, link, cccd: 0x0d)
        _ = rig.take(link.handle)
        rig.radio.latency = second
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.advance(milliseconds: 1_100)
        // The restore is out and has not answered: the radio's value is not the guest's yet.
        rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [0xe1])
        rig.settle()
        #expect(rig.take(link.handle).isEmpty)
        rig.advance(milliseconds: 1_000)
        rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [0xe2])
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1b, 0x0c, 0x00, 0xe2]])
    }

    @Test func aGuestSubscribeInFlightAtARebuildIsEndedAtTheRadioWhenItAnswers() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(15), name: "Late",
            services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: characteristics(1, base: 0x3001))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        rig.radio.clearCalls()
        rig.radio.latency = 10 * second
        rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: L2capChannel.att, payload: [0x12, 0x0d, 0x00, 0x01, 0x00])))
        rig.settle()
        let issued = setNotifies(rig, on: true)
        #expect(issued.count == 1)
        rig.radio.latency = 0
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.settle()
        // The guest's write is answered with an error and its subscription is the radio's to end, once it answers.
        #expect(rig.take(link.handle) == [[0x01, 0x12, 0x0d, 0x00, 0x0e]])
        #expect(setNotifies(rig, on: false).isEmpty)
        rig.advance(milliseconds: 10_001)
        #expect(setNotifies(rig, on: false) == issued)
        #expect(cccd(rig, link, 0x0d) == [0x0b, 0, 0])
    }

    // MARK: Prepared writes and a failed rediscovery

    @Test func anExecuteWriteAfterARebuildRetiredThePreparedWritesIsAnErrorAndWritesNothing() {
        let rig = BridgeRig()
        let box = ScriptedPeripheral.box(key: BridgeRig.key(16))
        let link = rig.link(box)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        let prepare: [UInt8] = [0x16] + rig.le(Box.writable) + [0x00, 0x00, 0xaa, 0xbb]
        #expect(rig.request(link.handle, prepare) == [0x17] + Array(prepare[1...]))
        let before = box.received.count
        rig.radio.changeDatabase(box.key) { _ in }
        rig.settle()
        // The guest's fragments went with the old table: what it asks to be written is not what is held.
        #expect(rig.request(link.handle, [0x18, 0x01]) == [0x01, 0x18] + rig.le(Box.writable) + [0x0e])
        #expect(box.received.count == before)
        // It is told once: the next prepared write and execute work.
        #expect(rig.request(link.handle, prepare) == [0x17] + Array(prepare[1...]))
        #expect(rig.request(link.handle, [0x18, 0x01]) == [0x19])
        #expect(box.received.count == before + 1)
    }

    @Test func anExecuteWriteThatCancelsAfterARebuildRetiredThePreparedWritesIsAnswered() {
        let rig = BridgeRig()
        let box = ScriptedPeripheral.box(key: BridgeRig.key(17))
        let link = rig.link(box)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        #expect(rig.request(link.handle, [0x16] + rig.le(Box.writable) + [0x00, 0x00, 0xaa])?.first == 0x17)
        rig.radio.changeDatabase(box.key) { _ in }
        rig.settle()
        #expect(rig.request(link.handle, [0x18, 0x00]) == [0x19])
        // Cancelling told the guest nothing was lost: a later execute has nothing to complain of.
        #expect(rig.request(link.handle, [0x18, 0x01]) == [0x19])
    }

    // A rediscovery that fails is read again at once while the guest holds a subscription or is owed the announcement.
    @Test func aFailedRediscoveryIsReadAgainAtOnceWhileTheGuestIsOwedTheAnnouncement() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(18), name: "Listen",
            services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: characteristics(1, base: 0x3001))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        #expect(rig.request(link.handle, [0x12] + rig.le(AttTable.serviceChangedCCCDHandle) + [0x02, 0x00]) == [0x13])
        _ = rig.take(link.handle)
        rig.radio.clearCalls()
        rig.radio.latency = 3600 * second
        rig.radio.changeDatabase(peripheral.key) { _ in }
        let first = rig.radio.lastDiscoveryOperation(link.key)!
        rig.radio.latency = 0
        rig.radio.deliverDiscovered(link.key, .failure(.other), operation: first)
        rig.settle()
        // No request of the guest asked for it: the table was read again, and the guest was told what changed.
        #expect(discoveries(rig, link.key) == 2)
        #expect(rig.take(link.handle).contains(serviceChanged))
        #expect(rig.bridge.linkCount == 1)
    }

    @Test func aFailedRediscoveryIsReadAgainAtOnceWhileTheGuestHoldsASubscription() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(19), name: "Listen",
            services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: characteristics(1, base: 0x3001))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        subscribe(rig, link, cccd: 0x0d)
        rig.radio.clearCalls()
        rig.radio.latency = 3600 * second
        rig.radio.changeDatabase(peripheral.key) { _ in }
        let first = rig.radio.lastDiscoveryOperation(link.key)!
        rig.radio.latency = 0
        rig.radio.deliverDiscovered(link.key, .failure(.other), operation: first)
        rig.settle()
        #expect(discoveries(rig, link.key) == 2)
        _ = rig.take(link.handle)
        // The subscription came back with the table.
        rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [0x77])
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1b, 0x0c, 0x00, 0x77]])
    }

    @Test func theRetriesOfAFailedRediscoveryAreBoundedAndThenTheLinkEnds() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(20), name: "Silent",
            services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: characteristics(1, base: 0x3001))])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        subscribe(rig, link, cccd: 0x0d)
        rig.radio.clearCalls()
        rig.radio.latency = 3600 * second
        rig.radio.changeDatabase(peripheral.key) { _ in }
        for _ in 0..<BluetoothLimits.discoveryFailuresBeforeDisconnect {
            rig.radio.deliverDiscovered(link.key, .failure(.other), operation: rig.radio.lastDiscoveryOperation(link.key)!)
            rig.settle()
        }
        #expect(discoveries(rig, link.key) == BluetoothLimits.discoveryFailuresBeforeDisconnect)
        #expect(rig.bridge.linkCount == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
    }

    @Test func aFailedRediscoveryOfALinkThatOwesNothingWaitsForARequestAndKeepsTheLink() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral.box(key: BridgeRig.key(24))
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        rig.radio.clearCalls()
        rig.radio.latency = 3600 * second
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.radio.deliverDiscovered(link.key, .failure(.other), operation: rig.radio.lastDiscoveryOperation(link.key)!)
        rig.settle()
        // No Service Changed is owed and nothing is subscribed: nothing asks again until the guest does.
        #expect(discoveries(rig, link.key) == 1)
        #expect(rig.bridge.linkCount == 1)
        rig.radio.latency = 0
        #expect(rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])?.first == 0x05)
        #expect(discoveries(rig, link.key) == 2)
    }

    @Test func aFailedFirstDiscoveryOfALinkTheGuestOnlyListensOnWaitsForARequest() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral.box(key: BridgeRig.key(21))
        let link = rig.link(peripheral)
        rig.radio.latency = 3600 * second
        rig.sendPDU(link.handle, channel: L2capChannel.att, [0x04, 1, 0, 1, 0])
        rig.radio.deliverDiscovered(link.key, .failure(.other), operation: rig.radio.lastDiscoveryOperation(link.key)!)
        rig.settle()
        // Nothing is subscribed and nothing is owed: it is the guest's next request that tries again.
        #expect(discoveries(rig, link.key) == 1)
        #expect(rig.bridge.linkCount == 1)
    }

    // MARK: Work against the old table

    @Test func aChangeDuringTheFirstDiscoveryStartsItAgain() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral.box(key: BridgeRig.key(8), name: "Box")
        let link = rig.link(peripheral)
        rig.radio.latency = second
        rig.sendPDU(link.handle, channel: L2capChannel.att, [0x0a, 0x03, 0x00])
        #expect(discoveries(rig, link.key) == 1)
        peripheral.name = "Moved"
        rig.radio.changeDatabase(link.key) {
            $0[0].characteristics.append(.init(uuid: BluetoothUUID(short: 0x2a99), properties: 0x02, value: [5]))
        }
        // The answer to the first discovery is what the radio saw before the change: it is not built from.
        rig.advance(milliseconds: 1_100)
        #expect(discoveries(rig, link.key) == 2)
        #expect(rig.take(link.handle).isEmpty)
        rig.advance(milliseconds: 1_100)
        #expect(rig.take(link.handle) == [[0x0b] + Array("Moved".utf8)])
        #expect(rig.bridge.counters.discoveryFailures == 0)
        rig.radio.latency = 0
        #expect(rig.request(link.handle, [0x0a, 0x1a, 0x00]) == [0x0b, 5])
    }

    @Test func aReadInFlightAtTheRebuildIsAnsweredWithAnErrorAndItsLateAnswerNeitherReachesTheGuestNorTheCache() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral.box(key: BridgeRig.key(9), name: "Box")
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        // The read answers after three seconds, with the 300 bytes the box has now.
        rig.radio.latency = 3 * second
        rig.sendPDU(link.handle, channel: L2capChannel.att, [0x0a] + rig.le(Box.readable))
        #expect(rig.take(link.handle).isEmpty)
        // The value changes with the database, and the rediscovery answers after half a second.
        rig.radio.latency = second / 2
        rig.radio.changeDatabase(peripheral.key) { $0[0].characteristics[0].value = [0xaa, 0xbb, 0xcc] }
        rig.advance(milliseconds: 600)
        #expect(rig.take(link.handle) == [[0x01, 0x0a, UInt8(Box.readable), 0x00, 0x0e]])
        let stale = rig.bridge.counters.radioStale
        rig.advance(milliseconds: 3_000)
        #expect(rig.take(link.handle).isEmpty)
        #expect(rig.bridge.counters.radioStale == stale + 1)
        // A blob read of what was read is not served from the old value: the radio is asked again.
        rig.radio.latency = 0
        #expect(rig.request(link.handle, [0x0c] + rig.le(Box.readable) + [0x01, 0x00]) == [0x0d, 0xbb, 0xcc])
    }

    @Test func writesWithoutResponseHeldAtTheRebuildAreDroppedAndTheirCreditsReturned() {
        let rig = BridgeRig()
        let stalled = ScriptedPeripheral.box(key: BridgeRig.key(10))
        let link = rig.link(stalled)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        stalled.writeBurst = 0
        for number in 0..<8 {
            rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x52] + rig.le(Box.noResponse) + [UInt8(number)])))
        }
        rig.advance(milliseconds: 20)
        #expect(rig.controller.state.creditsInUse == 8)
        rig.radio.clearCalls()
        rig.radio.changeDatabase(stalled.key) { _ in }
        rig.settle()
        #expect(rig.controller.state.links[link.handle]?.held == 0)
        // The credits go back to the guest in the next batch.
        rig.advance(milliseconds: 20)
        #expect(rig.controller.state.creditsInUse == 0)
        #expect(rig.bridge.counters.writesWithoutResponseDropped == 8)
        // Nothing of the old table reaches the radio when it is ready again.
        stalled.writeBurst = Int.max
        rig.advance(milliseconds: 100)
        #expect(!rig.radio.calls.contains { if case .write = $0 { return true } else { return false } })
        #expect(rig.bridge.linkCount == 1)
    }

    // MARK: Service Changed

    private let serviceChanged: [UInt8] = [0x1d, 0x08, 0x00, 0x0a, 0x00, 0xff, 0xff]

    @Test func theServiceChangedIndicationIsNotLostToAFullIndicationQueue() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral.box(key: BridgeRig.key(11))
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        #expect(rig.request(link.handle, [0x12, 0x09, 0x00, 0x02, 0x00]) == [0x13])
        subscribe(rig, link, cccd: Box.indicateCCCD, mode: 2)
        // The first value is out and unconfirmed, thirty-two wait, one more is dropped.
        for number in 0..<(BluetoothLimits.queuedIndications + 2) {
            rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [UInt8(number)])
        }
        rig.settle()
        #expect(rig.bridge.counters.indicationsDropped == 1)
        rig.radio.changeDatabase(peripheral.key) { _ in }
        rig.settle()
        var received = rig.take(link.handle)
        for _ in 0..<(BluetoothLimits.queuedIndications + 4) { received += rig.att(link.handle, [0x1e]) }
        #expect(received.contains(serviceChanged))
        // The value that made room is the oldest that waited, and it is counted.
        #expect(rig.bridge.counters.indicationsDropped == 2)
    }
}
