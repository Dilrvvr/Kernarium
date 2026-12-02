// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// The radio's answers to a connect and a discovery carry the operation they answer, and the bridge ignores an
/// answer whose operation is not the live one of its kind for the peer: a connect that was cancelled, a link that
/// was replaced, a discovery that was given up.
struct BluetoothBridgeOperationTests {
    private typealias Issued = ScriptedRadio.Issued

    private func guestConnects(_ rig: BridgeRig, _ box: ScriptedPeripheral) {
        rig.command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key)))
    }

    /// A box whose connects the radio leaves unanswered, with two connects asked of it: the first cancelled, the
    /// second live. The operations of the two.
    private func replacedConnect(_ rig: BridgeRig, number: UInt8) -> (box: ScriptedPeripheral, first: RadioOperation, second: RadioOperation) {
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(number)))
        rig.radio.silent.insert(box.key)
        guestConnects(rig, box)
        let first = rig.radio.lastConnectOperation(box.key)!
        rig.command(0x200e)
        guestConnects(rig, box)
        let second = rig.radio.lastConnectOperation(box.key)!
        return (box, first, second)
    }

    private func connectionHandles(_ events: [BluetoothEvent]) -> [UInt16] { events.compactMap(BridgeRig.connectionHandle) }

    // MARK: The operations

    @Test func eachConnectAndEachDiscoveryHasItsOwnOperationThatRisesAndSurvivesAReset() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(1)))
        _ = rig.request(link.handle, [0x04, 1, 0, 1, 0])
        rig.command(0x0c03)
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(2)))
        guestConnects(rig, box)
        let operations = rig.radio.issued.filter { $0.kind == .connect || $0.kind == .discover }.map(\.operation.raw)
        #expect(operations.count == 3)
        #expect(zip(operations, operations.dropFirst()).allSatisfy { $0 < $1 })
        #expect(Set(operations).count == operations.count)
    }

    @Test func aConnectIsIssuedAtOnceAfterACancelWithoutWaitingForTheRadio() {
        let rig = BridgeRig()
        let (box, first, second) = replacedConnect(rig, number: 3)
        #expect(first != second)
        #expect(
            rig.radio.issued.map { [$0.kind == .connect ? 1 : 2, $0.operation.raw] } == [[1, first.raw], [2, first.raw], [1, second.raw]])
        _ = box
    }

    // MARK: Amd6.4 (a) to (e)

    @Test func aLateSuccessOfACancelledConnectIsEndedAndNotReportedAndTheNewConnectStillCompletes() {
        let rig = BridgeRig()
        let (box, first, second) = replacedConnect(rig, number: 4)
        rig.radio.deliverConnected(box.key, operation: first)
        rig.settle()
        #expect(connectionHandles(rig.takeEvents()).isEmpty)
        // The radio has ended what it made under that operation: the bridge asks nothing and counts it.
        #expect(!rig.radio.issued.contains { $0.kind == .disconnect })
        #expect(rig.bridge.counters.radioStale == 1)
        #expect(rig.bridge.linkCount == 0)
        rig.radio.deliverConnected(box.key, operation: second)
        rig.settle()
        #expect(connectionHandles(rig.takeEvents()).count == 1)
        #expect(rig.bridge.linkCount == 1)
    }

    @Test func aLateFailureOfACancelledConnectIsNotTheNewConnectsFailure() {
        let rig = BridgeRig()
        let (box, first, second) = replacedConnect(rig, number: 5)
        _ = rig.takeEvents()
        rig.radio.deliverConnectFailed(box.key, operation: first)
        rig.settle()
        #expect(rig.takeEvents().isEmpty)
        #expect(rig.bridge.counters.radioStale == 1)
        // The second connect is still pending, and connects later.
        rig.radio.deliverConnected(box.key, operation: second)
        rig.settle()
        #expect(connectionHandles(rig.takeEvents()).count == 1)
    }

    @Test func anOldDisconnectAfterTheReplacementLinkIsIgnoredAndTheNewOnesEndsTheLink() {
        let rig = BridgeRig()
        let (box, first, second) = replacedConnect(rig, number: 6)
        rig.radio.deliverConnected(box.key, operation: second)
        rig.settle()
        #expect(rig.bridge.linkCount == 1)
        _ = rig.takeEvents()
        rig.radio.deliverDisconnected(box.key, .peripheralDisconnected, operation: first)
        rig.settle()
        #expect(rig.bridge.linkCount == 1)
        #expect(BridgeRig.disconnections(rig.takeEvents()).isEmpty)
        #expect(rig.bridge.counters.radioStale == 1)
        rig.radio.deliverDisconnected(box.key, .peripheralDisconnected, operation: second)
        rig.settle()
        #expect(rig.bridge.linkCount == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x13])
    }

    private func lookups(_ link: BridgeRig.Link, _ rig: BridgeRig) -> RadioOperation? { rig.radio.lastDiscoveryOperation(link.key) }

    @Test func twoDiscoveryCompletionsBuildTheTableOnlyFromTheLiveOperationInEitherOrder() {
        for liveFirst in [true, false] {
            let rig = BridgeRig()
            let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(7)))
            rig.radio.latency = 1000 * BluetoothLimits.nanosecondsPerSecond
            rig.sendPDU(link.handle, channel: L2capChannel.att, [0x04, 1, 0, 1, 0])
            let first = rig.radio.lastDiscoveryOperation(link.key)!
            // The first discovery times out; the guest's next request asks again, under a new operation.
            rig.advance(milliseconds: 20_100)
            #expect(rig.take(link.handle) == [[0x01, 0x04, 0x00, 0x00, 0x0e]])
            rig.sendPDU(link.handle, channel: L2capChannel.att, [0x04, 1, 0, 1, 0])
            let second = rig.radio.lastDiscoveryOperation(link.key)!
            #expect(first != second)
            let tree = AttributeTree(peerName: "Box", services: [])
            if liveFirst {
                rig.radio.deliverDiscovered(link.key, .success(tree), operation: second)
                rig.radio.deliverDiscovered(link.key, .success(tree), operation: first)
            } else {
                rig.radio.deliverDiscovered(link.key, .success(tree), operation: first)
                #expect(rig.take(link.handle).isEmpty)
                rig.radio.deliverDiscovered(link.key, .success(tree), operation: second)
            }
            rig.settle()
            #expect(rig.take(link.handle) == [[0x05, 1, 1, 0, 0x00, 0x28]])
            #expect(rig.bridge.counters.radioStale == 1)
            #expect(rig.bridge.linkCount == 1)
        }
    }

    @Test func anUnknownOperationOnEachOfTheFourEventsIsIgnoredAndCounted() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(8)))
        _ = rig.request(link.handle, [0x04, 1, 0, 1, 0])
        _ = rig.takeEvents()
        let unknown = RadioOperation(raw: 987_654)
        rig.bridge.radioConnected(link.key, unknown)
        rig.bridge.radioConnectFailed(link.key, unknown, .connectionFailed)
        rig.bridge.radioDisconnected(link.key, unknown, .peripheralDisconnected)
        rig.bridge.radioDiscovered(link.key, unknown, .success(AttributeTree(peerName: "Other", services: [])))
        rig.settle()
        #expect(rig.bridge.counters.radioStale == 4)
        #expect(rig.bridge.linkCount == 1)
        #expect(rig.takeEvents().isEmpty)
        // A connect result under an operation nobody issued is counted and draws no call of the bridge.
        #expect(!rig.radio.issued.contains { $0.kind == .disconnect && $0.operation == unknown })
        // The link's table was not replaced by the unknown discovery.
        #expect(rig.request(link.handle, [0x0a, 0x03, 0x00]) == [0x0b] + Array("Box".utf8))
    }

    @Test func aDuplicateConnectResultUnderTheLiveLinksOperationEndsNothing() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(9)))
        let operation = rig.radio.lastConnectOperation(link.key)!
        rig.radio.clearCalls()
        rig.radio.deliverConnected(link.key, operation: operation)
        rig.settle()
        #expect(rig.bridge.counters.radioStale == 1)
        #expect(rig.bridge.linkCount == 1)
        #expect(rig.radio.issued.isEmpty)
    }
}
