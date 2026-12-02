// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// How the radio says what it has to say: from a posted block, one item at a time, with what the bridge does with one
/// item withdrawing the items that follow it; and the sequences of Core Bluetooth callbacks and bridge calls that
/// used to reach the bridge as an answer under an operation that had ended.
struct BluetoothRadioDeliveryTests {
    private func peer(_ number: UInt8) -> PeerKey { PeerKey(bytes: [number]) }
    private func op(_ number: UInt64) -> RadioOperation { RadioOperation(raw: number) }

    /// The bridge side of the outbox: what it was told, and what it does about it.
    private final class Sink: BluetoothRadioEvents {
        var told: [String] = []
        var onConnected: ((PeerKey, RadioOperation) -> Void)?
        var insideSay = false
        var nested = false

        private func note(_ text: String) {
            if insideSay { nested = true }
            insideSay = true
            told.append(text)
            insideSay = false
        }

        func radioPower(_ power: RadioPower) { note("power \(power)") }
        func radioAdvertisement(_ advertisement: Advertisement) { note("advertisement") }
        func radioConnected(_ peer: PeerKey, _ operation: RadioOperation) {
            note("connected \(operation.raw)")
            onConnected?(peer, operation)
        }
        func radioConnectFailed(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError) { note("failed \(operation.raw)") }
        func radioDisconnected(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError?) { note("disconnected \(operation.raw)") }
        func radioDiscovered(_ peer: PeerKey, _ operation: RadioOperation, _ result: Result<AttributeTree, RadioError>) {
            note("discovered \(operation.raw)")
        }
        func radioServicesChanged(_ peer: PeerKey) { note("changed") }
        func radioValue(_ peer: PeerKey, _ attribute: AttributeID, _ result: Result<[UInt8], RadioError>) { note("value") }
        func radioWrote(_ peer: PeerKey, _ attribute: AttributeID, _ error: RadioError?) { note("wrote") }
        func radioNotifyState(_ peer: PeerKey, _ characteristic: AttributeID, _ error: RadioError?) { note("notify") }
        func radioReadyToWriteWithoutResponse(_ peer: PeerKey) { note("ready") }
        func radioRSSI(_ peer: PeerKey, _ rssi: Int8) { note("rssi") }
    }

    private final class Queue {
        var blocks: [() -> Void] = []
        func runAll() {
            while !blocks.isEmpty { blocks.removeFirst()() }
        }
    }

    private func makeOutbox() -> (outbox: RadioOutbox, queue: Queue, sink: Sink) {
        let queue = Queue()
        var attribution = RadioAttribution(clock: { 100 * BluetoothLimits.nanosecondsPerSecond })
        attribution.powerOn()
        let outbox = RadioOutbox(attribution: attribution, post: { queue.blocks.append($0) })
        let sink = Sink()
        outbox.events = sink
        return (outbox, queue, sink)
    }

    // MARK: The outbox

    @Test func nothingIsSaidInsideTheCallThatCausedIt() {
        let (outbox, queue, sink) = makeOutbox()
        // A callback of Core Bluetooth: the attribution decides, the radio asks for a pass, and returns.
        _ = outbox.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = outbox.attribution.didConnect(peer(1))
        outbox.attribution.post(.power(.on))
        outbox.schedule()
        outbox.schedule()
        #expect(sink.told.isEmpty)
        #expect(queue.blocks.count == 1)  // one block, however often it is asked for
        queue.runAll()
        #expect(sink.told == ["connected 1", "power on"])
        #expect(outbox.passes == 1)
    }

    @Test func aPassSaysAtMostItsShareAndPostsTheNext() {
        let (outbox, queue, sink) = makeOutbox()
        let share = RadioOutbox.itemsPerPass
        for _ in 0..<(share * 2 + 5) { outbox.attribution.post(.rssi(peer(1), -40)) }
        outbox.schedule()
        queue.blocks.removeFirst()()
        #expect(sink.told.count == share)
        #expect(queue.blocks.count == 1)
        queue.runAll()
        #expect(sink.told.count == share * 2 + 5)
        #expect(outbox.passes == 3)
        #expect(!outbox.attribution.hasReports)
    }

    @Test func whatTheBridgeDoesWithOneItemWithdrawsTheNextInTheSamePass() {
        let (outbox, queue, sink) = makeOutbox()
        // Two connects of two peripherals both succeeded; the bridge cancels the second when it hears of the first.
        _ = outbox.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = outbox.attribution.connect(peer(2), op(2), state: .disconnected)
        _ = outbox.attribution.didConnect(peer(1))
        _ = outbox.attribution.didConnect(peer(2))
        sink.onConnected = { [unowned outbox] key, _ in
            if key == PeerKey(bytes: [1]) { _ = outbox.attribution.cancelConnect(PeerKey(bytes: [2]), RadioOperation(raw: 2)) }
        }
        outbox.schedule()
        queue.runAll()
        #expect(sink.told == ["connected 1"])
    }

    @Test func aReleasedOutboxSaysNothingMore() {
        let (outbox, queue, sink) = makeOutbox()
        outbox.attribution.post(.power(.on))
        outbox.schedule()
        outbox.release()
        queue.runAll()
        #expect(sink.told.isEmpty)
        outbox.attribution.post(.power(.off))
        outbox.schedule()
        #expect(queue.blocks.isEmpty)
    }

    // MARK: Sequences against the real bridge

    @Test func aDisconnectionDuringADiscoveryLeavesNothingStaleAtTheBridge() {
        let rig = AttributionRig()
        let key = BridgeRig.key(1)
        guard let handle = rig.connect(key) else {
            Issue.record("the link was not made")
            return
        }
        rig.attRequest(handle, AttributionRig.servicesRequest)
        #expect(rig.radio.coreCalls.contains("chain 1"))
        // Core Bluetooth says the link timed out while the discovery runs.
        rig.radio.didDisconnect(key, .connectionTimeout)
        rig.settle()
        #expect(rig.bridge.counters.radioStale == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.0) == [handle])
    }

    @Test func aGuestCancelWithdrawsTheRefusalOfAConnectTheRadioCouldNotMake() {
        let rig = AttributionRig()
        let key = BridgeRig.key(2)
        rig.radio.hear(key)
        rig.settle()
        // Core Bluetooth forgot the peripheral (the radio's table is bounded), and the guest asks for a connection and
        // cancels it in one read of the stream.
        rig.radio.known.remove(key)
        let create = BluetoothWire.encode(
            guest: .command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: BridgeRig.address(of: key))))
        let cancel = BluetoothWire.encode(guest: .command(opcode: 0x200e, parameters: []))
        rig.controller.receive(create + cancel)
        rig.settle()
        #expect(rig.bridge.counters.radioStale == 0)
        #expect(rig.radio.coreCalls.isEmpty)
    }

    @Test func aConnectTheRadioCouldNotMakeIsAnsweredFailedWhenNobodyCancelsIt() {
        let rig = AttributionRig()
        let key = BridgeRig.key(3)
        rig.radio.hear(key)
        rig.settle()
        rig.radio.known.remove(key)
        rig.command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: key)))
        // The bridge retries a failed connect, and the third failure ends the procedure.
        rig.advance(seconds: 1)
        rig.advance(seconds: 2)
        let complete = rig.takeEvents().first { $0.subevent == 0x01 }
        #expect(complete?.parameters[1] == 0x3e)
        #expect(rig.radio.connectCalls.count == 3)
        #expect(rig.bridge.counters.radioStale == 0)
    }

    /// The guest's create to a peer the radio heard, issued and not yet answered.
    private func pendingCreate(_ rig: AttributionRig, _ key: PeerKey) {
        rig.radio.hear(key)
        rig.settle()
        _ = rig.takeEvents()
        rig.send(
            .command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: BridgeRig.address(of: key))))
        rig.settle()
        _ = rig.takeEvents()
    }

    @Test(arguments: [0, 1, 62, 63, 64, 65, 130])
    func aConnectSuccessThatWaitsWhenItsDisconnectArrivesIsAFailedCreateWhereverThePassesEnd(advertisements: Int) {
        let rig = AttributionRig()
        let key = BridgeRig.key(1)
        pendingCreate(rig, key)
        // The advertisements wait ahead, then the connect succeeds and its link is lost before the radio's pass runs:
        // with 63 ahead the success is the last item of the first pass and the disconnection the first of the next,
        // where the bridge would have published a handle for a link that is gone.
        for _ in 0..<advertisements { rig.radio.hear(BridgeRig.key(9)) }
        rig.radio.didConnect(key)
        rig.radio.didDisconnect(key, .connectionTimeout)
        rig.settle()
        let events = rig.takeEvents()
        #expect(events.compactMap(BridgeRig.connectionHandle).isEmpty, "a handle was published")
        #expect(BridgeRig.disconnections(events).isEmpty)
        #expect(rig.bridge.counters.radioStale == 0)
        // The create failed, and the bridge asks again as it does for any failed connect.
        rig.advance(seconds: 1)
        #expect(rig.radio.connectCalls.count == 2)
    }

    @Test func aSuccessThePassAlreadySaidAndTheDisconnectionThatFollowsAreBothTheGuestsToSee() {
        let rig = AttributionRig()
        let key = BridgeRig.key(2)
        pendingCreate(rig, key)
        for _ in 0..<63 { rig.radio.hear(BridgeRig.key(9)) }
        rig.radio.didConnect(key)
        // Only the first pass runs: it says the 63 advertisements and the success, and the link is lost after that.
        rig.radio.queue.items.removeFirst()()
        rig.radio.didDisconnect(key, .connectionTimeout)
        rig.settle()
        let events = rig.takeEvents()
        let handles = events.compactMap(BridgeRig.connectionHandle)
        #expect(handles.count == 1)
        #expect(BridgeRig.disconnections(events).map(\.0) == handles)
        #expect(rig.bridge.counters.radioStale == 0)
    }

    @Test func aRefusalMadeBehindALinksDisconnectionIsNotAStaleEventAtTheBridge() {
        let rig = AttributionRig()
        let key = BridgeRig.key(4)
        guard let handle = rig.connect(key) else {
            Issue.record("the link was not made")
            return
        }
        // The loss waits to be said; the guest's read, made before the bridge heard of it, is refused by the radio.
        rig.radio.didDisconnect(key, .connectionTimeout)
        rig.radio.read(key, AttributeID(raw: 1))
        rig.settle()
        #expect(rig.bridge.counters.radioStale == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.0) == [handle])
    }

    @Test func aRefusalMadeAfterThePowerLeftIsNotAStaleEventAtTheBridgeEither() {
        let rig = AttributionRig()
        let key = BridgeRig.key(5)
        guard let handle = rig.connect(key) else {
            Issue.record("the link was not made")
            return
        }
        rig.radio.powerOff()
        rig.radio.read(key, AttributeID(raw: 1))
        rig.settle()
        #expect(rig.bridge.counters.radioStale == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.0) == [handle])
    }
}
