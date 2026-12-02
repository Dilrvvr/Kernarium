// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// What the guest sees around a link's end, wherever the radio's passes (up to 64 items each, one item at a time) and
/// the bridge's posted work fall between the radio's callbacks. The contract at the guest's boundary:
/// - a connection handle the guest was given is followed by its Disconnection Complete once the link is gone, exactly
///   once; a link lost before the controller was told is a failed create and no handle;
/// - no ATT PDU for a handle comes after that handle's Disconnection Complete.
/// A handle followed by its disconnection is correct, and a reply said before the loss was made is the guest's.
struct BluetoothRadioBoundaryTests {
    /// Advertisements ahead of the item under test: with 63 it is the last of a pass, and the next item the first of
    /// the next.
    static let ahead = [0, 1, 62, 63, 64, 65, 130]
    /// How many queued blocks run before the loss's callback is made (the callbacks land at every point of the queue).
    static let positions = Array(0...5)

    /// A loss, advertisements ahead, and the blocks run before the loss's callback is made.
    struct Position: Sendable, CustomTestStringConvertible {
        var loss: Loss
        var advertisements: Int
        var blocks: Int
        var testDescription: String { "\(loss), \(advertisements) ahead, \(blocks) blocks run" }
    }

    static let everyPosition: [Position] = Loss.allCases.flatMap { loss in
        ahead.flatMap { advertisements in positions.map { Position(loss: loss, advertisements: advertisements, blocks: $0) } }
    }

    static let everyLossAndCount: [Position] = Loss.allCases.flatMap { loss in
        ahead.map { Position(loss: loss, advertisements: $0, blocks: 0) }
    }

    /// The box's tree as the scripted radio would discover it (the attribute ids count from 1 in discovery order).
    private static func boxTree(_ key: PeerKey) -> AttributeTree {
        let peripheral = ScriptedPeripheral.box(key: key)
        var next: UInt32 = 1
        var services: [AttributeTree.Service] = []
        for service in peripheral.services {
            var characteristics: [AttributeTree.Characteristic] = []
            for characteristic in service.characteristics {
                let id = AttributeID(raw: next)
                next += 1
                var descriptors: [AttributeTree.Descriptor] = []
                for descriptor in characteristic.descriptors {
                    descriptors.append(AttributeTree.Descriptor(id: AttributeID(raw: next), uuid: descriptor.uuid))
                    next += 1
                }
                characteristics.append(
                    AttributeTree.Characteristic(
                        id: id, uuid: characteristic.uuid, properties: characteristic.properties, descriptors: descriptors))
            }
            services.append(
                AttributeTree.Service(
                    uuid: service.uuid, primary: service.primary, includes: service.includes, characteristics: characteristics))
        }
        return AttributeTree(peerName: peripheral.name, services: services)
    }

    /// The characteristic of the box that indicates (the fourth).
    private static let indicating = AttributeID(raw: 4)

    enum Loss: CaseIterable, Sendable {
        case disconnection, powerLoss

        func happen(_ rig: AttributionRig, _ key: PeerKey) {
            switch self {
            case .disconnection: rig.radio.didDisconnect(key, .connectionTimeout)
            case .powerLoss: rig.radio.powerOff()
            }
        }
    }

    /// Runs `blocks` of what is queued, then the loss, then everything else.
    private func lose(_ rig: AttributionRig, _ key: PeerKey, _ loss: Loss, afterBlocks blocks: Int) {
        for _ in 0..<blocks where !rig.radio.queue.items.isEmpty { rig.radio.queue.items.removeFirst()() }
        loss.happen(rig, key)
        rig.settle()
        // The bridge asks again for a create it still holds, and the guest reads what is left.
        rig.advance(seconds: 3)
    }

    /// The contract, for what the guest received: every handle given ends once, and nothing for a handle follows its end.
    private func expectTheContract(_ received: [AttributionRig.Received], given already: [UInt16] = [], _ label: String) {
        var given = already
        var ended: [UInt16] = []
        for item in received {
            switch item {
            case .event(let event):
                if let handle = BridgeRig.connectionHandle(event) { given.append(handle) }
                for (handle, _) in BridgeRig.disconnections([event]) {
                    #expect(given.contains(handle), "a disconnection of a handle never given: \(label)")
                    #expect(!ended.contains(handle), "a handle ended twice: \(label)")
                    ended.append(handle)
                }
            case .att(let handle, _):
                #expect(!ended.contains(handle), "an ATT PDU after the end of its link: \(label)")
            }
        }
        #expect(Set(ended) == Set(given), "a handle that was never ended: \(label)")
    }

    // MARK: The scenes

    private typealias Scene = (received: [AttributionRig.Received], given: [UInt16])

    /// A connect's success and the loss of its link, after the advertisements.
    private func connectScene(_ position: Position) -> Scene {
        let rig = AttributionRig()
        let key = BridgeRig.key(1)
        rig.radio.hear(key)
        rig.settle()
        _ = rig.takeReceived()
        rig.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: BridgeRig.address(of: key))))
        rig.settle()
        for _ in 0..<position.advertisements { rig.radio.hear(BridgeRig.key(9)) }
        rig.radio.didConnect(key)
        lose(rig, key, position.loss, afterBlocks: position.blocks)
        return (rig.takeReceived(), [])
    }

    /// A discovery's answer (the guest's service list) and the loss of the link.
    private func discoveryScene(_ position: Position) -> Scene {
        let rig = AttributionRig()
        let key = BridgeRig.key(2)
        guard let handle = rig.connect(key) else { return ([], []) }
        // The guest's first request asks the radio to discover; the chain answers behind the advertisements.
        rig.attRequest(handle, AttributionRig.servicesRequest)
        _ = rig.takeReceived()
        for _ in 0..<position.advertisements { rig.radio.hear(BridgeRig.key(9)) }
        rig.radio.chainEnded(key, .success(Self.boxTree(key)))
        lose(rig, key, position.loss, afterBlocks: position.blocks)
        return (rig.takeReceived(), [handle])
    }

    /// An indication of the box's indicating value, and the loss of the link; the guest reads at once or late.
    private func indicationScene(_ position: Position, guestReadsLate: Bool = false) -> Scene {
        let rig = AttributionRig()
        let key = BridgeRig.key(3)
        guard let handle = rig.connect(key) else { return ([], []) }
        rig.attRequest(handle, AttributionRig.servicesRequest)
        rig.radio.chainEnded(key, .success(Self.boxTree(key)))
        rig.settle()
        // The guest enables indications of the box's indicating value.
        rig.attRequest(handle, [0x12] + [UInt8(BridgeRig.Box.indicateCCCD & 0xff), UInt8(BridgeRig.Box.indicateCCCD >> 8), 2, 0])
        _ = rig.takeReceived()
        rig.guestReads = !guestReadsLate
        for _ in 0..<position.advertisements { rig.radio.hear(BridgeRig.key(9)) }
        rig.radio.notify(key, Self.indicating, [1])
        lose(rig, key, position.loss, afterBlocks: position.blocks)
        rig.guestReads = true
        rig.settle()
        return (rig.takeReceived(), [handle])
    }

    // MARK: A connect's success and the loss

    @Test(arguments: BluetoothRadioBoundaryTests.everyPosition)
    func aConnectSuccessAndTheLossOfTheLinkAreAFailedCreateOrAHandleThatEnds(position: Position) {
        let scene = connectScene(position)
        expectTheContract(scene.received, given: scene.given, position.testDescription)
    }

    // MARK: A discovery's answer and the loss

    @Test(arguments: BluetoothRadioBoundaryTests.everyPosition)
    func aDiscoveryAnswerAndTheLossOfTheLinkNeverPutAnAnswerAfterTheEnd(position: Position) {
        let scene = discoveryScene(position)
        #expect(!scene.given.isEmpty)
        expectTheContract(scene.received, given: scene.given, position.testDescription)
    }

    // MARK: A value's indication and the loss

    @Test(arguments: BluetoothRadioBoundaryTests.everyPosition)
    func anIndicationAndTheLossOfTheLinkNeverPutAnIndicationAfterTheEnd(position: Position) {
        let scene = indicationScene(position)
        #expect(!scene.given.isEmpty)
        expectTheContract(scene.received, given: scene.given, position.testDescription)
    }

    // MARK: A guest that reads late

    @Test(arguments: BluetoothRadioBoundaryTests.everyLossAndCount)
    func aGuestThatReadsLateFindsTheSameOrderOfWhatWasSentToIt(position: Position) {
        let scene = indicationScene(position, guestReadsLate: true)
        #expect(!scene.given.isEmpty)
        expectTheContract(scene.received, given: scene.given, position.testDescription + ", the guest reads late")
    }

    // MARK: The positions reach what they are meant to

    @Test func thePositionsGiveAFailedCreateAHandleThatEndsAndAnAnswerBeforeTheEnd() {
        var failedCreates = 0
        var endedHandles = 0
        var answersBeforeTheEnd = 0
        var indicationsBeforeTheEnd = 0
        var lostBeforeTheAnswer = 0
        for position in Self.everyPosition {
            let connect = connectScene(position)
            let handles = connect.received.compactMap { item -> UInt16? in
                if case .event(let event) = item { BridgeRig.connectionHandle(event) } else { nil }
            }
            if handles.isEmpty { failedCreates += 1 } else { endedHandles += 1 }
            for (scene, isIndication) in [(discoveryScene(position), false), (indicationScene(position), true)] {
                var ended = false
                var answered = false
                for item in scene.received {
                    switch item {
                    case .event(let event):
                        if !BridgeRig.disconnections([event]).isEmpty { ended = true }
                    case .att(_, let pdu):
                        if !ended, pdu.first == (isIndication ? 0x1d : 0x11) { answered = true }
                    }
                }
                if answered { if isIndication { indicationsBeforeTheEnd += 1 } else { answersBeforeTheEnd += 1 } } else { lostBeforeTheAnswer += 1 }
            }
        }
        #expect(failedCreates > 0 && endedHandles > 0)
        #expect(answersBeforeTheEnd > 0 && indicationsBeforeTheEnd > 0 && lostBeforeTheAnswer > 0)
    }
}
