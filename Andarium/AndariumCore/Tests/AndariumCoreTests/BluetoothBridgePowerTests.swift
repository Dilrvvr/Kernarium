// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// What the radio's power does to the links and the connects the bridge holds, and what a failed connect that the
/// guest cancels meanwhile says to the controller.
struct BluetoothBridgePowerTests {
    private func connect(_ rig: BridgeRig, _ box: ScriptedPeripheral) {
        rig.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key))))
    }

    private func connects(_ rig: BridgeRig, _ key: PeerKey) -> [RadioOperation] {
        rig.radio.issued.filter { $0.kind == .connect && $0.peer == key }.map(\.operation)
    }

    // MARK: A link on a radio that lost power

    @Test func aPowerLossBetweenTheRadiosConnectAndTheControllerBeingToldIsAFailedAttemptNotALink() {
        let rig = BridgeRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(1)))
        rig.radio.silent.insert(box.key)
        connect(rig, box)
        while !rig.posts.items.isEmpty { rig.posts.items.removeFirst()() }
        // The radio connects: the bridge has the news to post. Power is lost before the post runs.
        rig.radio.answerConnect(box.key, success: true)
        #expect(!rig.posts.items.isEmpty)
        rig.bridge.radioPower(.off)
        rig.settle()
        #expect(rig.takeEvents().compactMap(BridgeRig.connectionHandle).isEmpty)
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.controller.state.links.isEmpty)
        // The attempt failed, as a connect that timed out does: the controller tries again after a second,
        // once the radio is on.
        rig.bridge.radioPower(.on)
        rig.advance(milliseconds: 1100)
        #expect(connects(rig, box.key).count == 2)
    }

    @Test func aPowerLossAndReturnBeforeTheControllerIsToldStillFailsTheAttempt() {
        let rig = BridgeRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(2)))
        rig.radio.silent.insert(box.key)
        connect(rig, box)
        while !rig.posts.items.isEmpty { rig.posts.items.removeFirst()() }
        rig.radio.answerConnect(box.key, success: true)
        rig.bridge.radioPower(.off)
        rig.bridge.radioPower(.on)
        rig.settle()
        // The radio lost the link with its power: no link, and the connect is asked again under a new operation.
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.takeEvents().compactMap(BridgeRig.connectionHandle).isEmpty)
        rig.advance(milliseconds: 1100)
        let all = connects(rig, box.key)
        #expect(all.count == 2 && all[0] != all[1])
    }

    @Test func aPowerLossEndsEveryLinkAndLeavesNoTimer() {
        let rig = BridgeRig()
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(3)))
        rig.bridge.radioPower(.off)
        rig.settle()
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.bridge.nextDeadline == nil)
        _ = link
    }

    // MARK: Each radio connect is issued once

    @Test func nothingIsAskedOfTheRadioWhileItsPowerIsUnknownAndEachConnectIsIssuedOnceWhenItIsOn() {
        let rig = BridgeRig(radioPower: .unknown)
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(4)))
        rig.radio.silent.insert(box.key)
        rig.scan(true)
        connect(rig, box)
        rig.settle()
        #expect(rig.radio.calls.isEmpty)
        rig.bridge.radioPower(.on)
        rig.settle()
        #expect(connects(rig, box.key).count == 1)
        #expect(rig.radio.calls.contains(.scanning(true, allowDuplicates: true)))
    }

    @Test func aConnectLostWithThePowerIsAskedAgainOnceItIsOnUnderANewOperation() {
        let rig = BridgeRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(5)))
        rig.radio.silent.insert(box.key)
        connect(rig, box)
        rig.settle()
        let first = connects(rig, box.key)
        #expect(first.count == 1)
        rig.bridge.radioPower(.off)
        rig.settle()
        #expect(connects(rig, box.key).count == 1)
        rig.bridge.radioPower(.on)
        rig.bridge.radioPower(.on)
        rig.settle()
        let all = connects(rig, box.key)
        #expect(all.count == 2)
        #expect(all[1] != all[0])
        // What the radio says under the lost operation is stale; the new operation completes the attempt.
        rig.radio.deliverConnected(box.key, operation: all[0])
        rig.settle()
        #expect(rig.bridge.linkCount == 0)
        rig.radio.deliverConnected(box.key, operation: all[1])
        rig.settle()
        #expect(rig.takeEvents().compactMap(BridgeRig.connectionHandle).count == 1)
    }

    @Test func aDisconnectOfAConnectThatIsStillConnectingEndsTheAttempt() {
        let rig = BridgeRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(6)))
        rig.radio.silent.insert(box.key)
        connect(rig, box)
        rig.settle()
        _ = rig.takeEvents()
        rig.radio.deliverDisconnected(box.key, .connectionFailed)
        rig.settle()
        #expect(rig.bridge.counters.radioStale == 0)
        // The attempt is over, not pending: the controller tries again after a second, under a new operation.
        rig.radio.silent.remove(box.key)
        rig.advance(milliseconds: 1100)
        let all = connects(rig, box.key)
        #expect(all.count == 2 && all[0] != all[1])
        #expect(rig.takeEvents().compactMap(BridgeRig.connectionHandle).count == 1)
    }

    // MARK: A connect that failed and was cancelled meanwhile

    private final class RecordingEvents: HciLinkEvents {
        var failures: [HciConnectAttempt] = []
        var connected: [HciConnectAttempt] = []
        func linkAdvertisement(_ report: HciAdvertisingReport) {}
        func linkConnected(_ attempt: HciConnectAttempt) -> UInt16? {
            connected.append(attempt)
            return nil
        }
        func linkConnectFailed(_ attempt: HciConnectAttempt) { failures.append(attempt) }
        func linkDisconnected(handle: UInt16, reason: UInt8) {}
        func linkACL(handle: UInt16, pdu: [UInt8]) -> Bool { true }
        func linkReleaseCredit(handle: UInt16) {}
        func linkRSSI(handle: UInt16, rssi: Int8) {}
    }

    @Test func aPostedConnectFailureIsNotDeliveredAfterTheAttemptWasCancelled() {
        var posts: [() -> Void] = []
        let radio = ScriptedRadio(clock: { 0 })
        let bridge = BluetoothBridge(radio: radio, salt: BridgeRig.salt, clock: { 0 }, post: { posts.append($0) })
        let recorder = RecordingEvents()
        bridge.events = recorder
        radio.events = bridge
        bridge.radioPower(.on)
        let box = ScriptedPeripheral.box(key: BridgeRig.key(7))
        radio.add(box)
        radio.silent.insert(box.key)
        radio.advertise(box.key)
        while !posts.isEmpty { posts.removeFirst()() }
        let attempt = HciConnectAttempt(raw: 1)
        #expect(bridge.connect(BridgeRig.address(of: box.key), attempt: attempt))
        radio.deliverConnectFailed(box.key)
        // The failure is posted; the guest cancels before the post runs.
        #expect(!posts.isEmpty)
        bridge.cancelConnect(attempt)
        while !posts.isEmpty { posts.removeFirst()() }
        #expect(recorder.failures.isEmpty)
        // The same failure, with no cancel, is delivered once.
        let second = HciConnectAttempt(raw: 2)
        #expect(bridge.connect(BridgeRig.address(of: box.key), attempt: second))
        radio.deliverConnectFailed(box.key)
        while !posts.isEmpty { posts.removeFirst()() }
        #expect(recorder.failures == [second])
    }
}
