// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// Seeded runs of a hostile guest (ATT, L2CAP, signaling, pairing, HCI) against peripherals that misbehave
/// (values of any size, errors, silence, services that change, links that drop). Nothing may trap, and the
/// bounds hold at every step: the bridge's memory and the controller's together stay under the ceiling, every
/// close of the stream is recorded, and the controller's seam is never called from inside a call of its own.
struct BluetoothBridgeFuzzTests {
    private static let attributeOpcodes: [UInt8] = [
        0x02, 0x04, 0x06, 0x08, 0x0a, 0x0c, 0x0e, 0x10, 0x12, 0x16, 0x18, 0x20, 0x52, 0xd2, 0x1e, 0x1d, 0x1b, 0x00, 0x01, 0xff, 0x30,
    ]

    private func randomBytes(_ generator: inout BluetoothFuzzGenerator, maximum: Int) -> [UInt8] {
        (0..<Int.random(in: 0...maximum, using: &generator)).map { _ in UInt8.random(in: 0...255, using: &generator) }
    }

    private func guestPDU(_ generator: inout BluetoothFuzzGenerator) -> (channel: UInt16, payload: [UInt8]) {
        switch Int.random(in: 0..<10, using: &generator) {
        case 0:
            return (5, randomBytes(&generator, maximum: 80))
        case 1:
            return (6, randomBytes(&generator, maximum: 70))
        case 2:
            return (UInt16.random(in: 0...12, using: &generator), randomBytes(&generator, maximum: 40))
        default:
            // An ATT request with fields drawn from the handles of the peripherals and the odd ones.
            var payload = [Self.attributeOpcodes.randomElement(using: &generator)!]
            for _ in 0..<Int.random(in: 0...6, using: &generator) {
                let handle = [UInt16.random(in: 0...0x30, using: &generator), 0x0c, 0x0d, 0x0e, 0xffff, 0].randomElement(using: &generator)!
                payload += [UInt8(handle & 0xff), UInt8(handle >> 8)]
            }
            payload += randomBytes(&generator, maximum: Bool.random(using: &generator) ? 20 : 600)
            return (4, payload)
        }
    }

    @Test(arguments: [UInt64(1), 2, 3, 4, 5, 6]) func aHostileGuestAndMisbehavingPeripheralsBreakNoInvariant(seed: UInt64) {
        var generator = BluetoothFuzzGenerator(state: seed)
        let rig = BridgeRig()
        rig.radio.latency = [0, 0, 50 * BluetoothLimits.nanosecondsPerMillisecond].randomElement(using: &generator)!
        var peripherals: [ScriptedPeripheral] = []
        for number in 0..<6 {
            let peripheral = number % 2 == 0 ? ScriptedPeripheral.box(key: BridgeRig.key(UInt8(number))) : ScriptedPeripheral.heartRate(key: BridgeRig.key(UInt8(number)))
            peripheral.maximumWriteWithoutResponse = [514, 100, 20].randomElement(using: &generator)!
            peripherals.append(peripheral)
            rig.add(peripheral)
        }
        var handles: [UInt16] = []
        var closesSeen = 0
        for _ in 0..<1500 {
            switch Int.random(in: 0..<12, using: &generator) {
            case 0, 1, 2, 3:
                // A PDU, in fragments of random sizes, for a handle the guest has or one it does not.
                let handle = Bool.random(using: &generator) ? (handles.randomElement(using: &generator) ?? 1) : UInt16.random(in: 0...6, using: &generator)
                let (channel, payload) = guestPDU(&generator)
                let whole = L2capChannel.frame(channel: channel, payload: payload)
                var offset = 0
                while offset < whole.count {
                    let size = Int.random(in: 1...251, using: &generator)
                    let end = min(whole.count, offset + size)
                    // Packet boundary flags: usually the right ones, sometimes any.
                    let flags: UInt16 = Int.random(in: 0..<8, using: &generator) == 0 ? UInt16.random(in: 0...3, using: &generator) << 12 : (offset == 0 ? 0x2000 : 0x1000)
                    rig.send(.acl(handleAndFlags: handle | flags, data: Array(whole[offset..<end])))
                    offset = end
                }
            case 4:
                // Connect to a peripheral, or disconnect a link.
                if let peripheral = peripherals.randomElement(using: &generator), Bool.random(using: &generator) {
                    rig.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: BridgeRig.address(of: peripheral.key))))
                } else if let handle = handles.randomElement(using: &generator) {
                    rig.send(.command(opcode: 0x0406, parameters: rig.le(handle) + [0x13]))
                }
            case 5:
                rig.send(.command(opcode: [0x200e, 0x0c03, 0x200c, 0x2019, 0x1405][Int.random(in: 0..<5, using: &generator)], parameters: Bool.random(using: &generator) ? [1, 0] : [0, 0]))
            case 6:
                if let peripheral = peripherals.randomElement(using: &generator) {
                    rig.radio.notify(
                        peripheral.key, service: 0, characteristic: 0, value: randomBytes(&generator, maximum: Bool.random(using: &generator) ? 30 : 700))
                }
            case 7:
                if let peripheral = peripherals.randomElement(using: &generator) {
                    if Bool.random(using: &generator) { rig.radio.lose(peripheral.key, error: [.connectionTimeout, .peripheralDisconnected, .other].randomElement(using: &generator)!) }
                    peripheral.present = Bool.random(using: &generator) || peripheral.present
                    rig.radio.advertise(peripheral.key)
                }
            case 8:
                if let peripheral = peripherals.randomElement(using: &generator) {
                    rig.radio.changeDatabase(peripheral.key) {
                        if Bool.random(using: &generator), !$0[0].characteristics.isEmpty { $0[0].characteristics.removeLast() } else {
                            $0[0].characteristics.append(.init(uuid: BluetoothUUID(short: 0x2a99), properties: 0x1a, value: [1]))
                        }
                    }
                }
            case 9:
                // The radio says things nobody asked for.
                let key = peripherals.randomElement(using: &generator)!.key
                let id = AttributeID(raw: UInt32.random(in: 0...40, using: &generator))
                switch Int.random(in: 0..<6, using: &generator) {
                case 0: rig.bridge.radioValue(key, id, .success(randomBytes(&generator, maximum: 600)))
                case 1: rig.bridge.radioValue(key, id, .failure(.att(UInt8.random(in: 0...255, using: &generator))))
                case 2: rig.bridge.radioWrote(key, id, Bool.random(using: &generator) ? nil : .other)
                case 3: rig.bridge.radioNotifyState(key, id, nil)
                case 4: rig.bridge.radioReadyToWriteWithoutResponse(key)
                default:
                    rig.bridge.radioDiscovered(key, RadioOperation(raw: UInt64.random(in: 0...60, using: &generator)), .failure(.other))
                }
            case 10:
                rig.readOutput = Bool.random(using: &generator)
            default:
                rig.now += UInt64.random(in: 0...3000, using: &generator) * BluetoothLimits.nanosecondsPerMillisecond
            }
            rig.advance(milliseconds: UInt64.random(in: 0...30, using: &generator))
            // The handles the controller has made, for the guest's next packets.
            handles = Array(rig.controller.state.links.keys)
            #expect(rig.controller.memoryUse + rig.bridge.memoryUse <= BluetoothLimits.memoryCeiling)
            #expect(rig.controller.outputByteCount <= BluetoothLimits.outbound)
            if rig.controller.violation != nil {
                closesSeen += 1
                rig.readOutput = true
                rig.reopen()
                handles = []
            }
        }
        #expect(rig.closes.count == closesSeen)
        #expect(rig.controller.counters.layerReentries == 0)
        // The run reached the layers it is meant to: links were made, and requests answered or refused.
        let counters = rig.bridge.counters
        #expect(counters.attRequests > 0)
        #expect(counters.advertisementsHeard > 0)
        #expect(counters.l2capDrops + counters.attMalformed + counters.attErrors > 0)
        // A guest that ends it all leaves nothing: no link, no timer.
        rig.readOutput = true
        rig.command(0x0c03)
        rig.advance(milliseconds: 3000)
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.bridge.nextDeadline == nil)
    }
}
