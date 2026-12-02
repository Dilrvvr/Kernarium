// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// A radio that creates its central manager only when the guest uses Bluetooth: it is silent until the bridge says it
/// is needed, and the bridge says so once, at the guest's first scan or connect. What the guest asked is held until
/// the radio says it is on, and the guest is answered as it is for a radio that is on.
struct BluetoothBridgeRadioNeedTests {
    private func lazyRig(_ answer: RadioPower? = .on) -> BridgeRig {
        BridgeRig(radioPower: .unknown, radioOnNeed: answer)
    }

    private func scanParameters() -> [UInt8] { [0] + HciEvents.le16(0x10) + HciEvents.le16(0x10) + [0, 0] }

    /// Whether `events` hold a Command Complete (or Command Status) of the opcode with status 0.
    private func succeeded(_ events: [BluetoothEvent], opcode: UInt16, status: Bool = false) -> Bool {
        events.contains { event in
            if status {
                return event.code == HciEventCode.commandStatus && event.parameters.count >= 4 && event.parameters[0] == 0
                    && UInt16(event.parameters[2]) | UInt16(event.parameters[3]) << 8 == opcode
            }
            return event.code == HciEventCode.commandComplete && event.parameters.count >= 4
                && UInt16(event.parameters[1]) | UInt16(event.parameters[2]) << 8 == opcode && event.parameters[3] == 0
        }
    }

    private func scanCalls(_ rig: BridgeRig) -> [ScriptedRadio.Call] {
        rig.radio.calls.filter { if case .scanning = $0 { true } else { false } }
    }

    @Test func aRunWithNoScanAndNoConnectNeverAsksForTheRadio() {
        let rig = lazyRig()
        rig.command(0x0c03)
        rig.send(.control(.closed, body: []))
        rig.send(.control(.open, body: []))
        rig.settle()
        rig.reopen()
        rig.command(0x0c03)
        #expect(rig.radio.neededCount == 0)
        #expect(rig.radio.calls.isEmpty)
    }

    @Test func aScanEnableWhileThePowerIsUnknownAsksOnceIsAnsweredAtOnceAndStartsAfterOn() {
        let rig = lazyRig(nil)
        rig.command(0x200b, scanParameters())
        let enable = rig.command(0x200c, [1, 0])
        #expect(rig.radio.neededCount == 1)
        #expect(succeeded(enable, opcode: 0x200c))
        // The radio has not answered: nothing is asked of it.
        #expect(scanCalls(rig).isEmpty)
        rig.bridge.radioPower(.on)
        rig.settle()
        #expect(scanCalls(rig) == [.scanning(true, allowDuplicates: true)])
    }

    @Test func aRadioThatAnswersToTheCallIsHeardAfterTheCall() {
        let rig = lazyRig(.on)
        rig.command(0x200b, scanParameters())
        let enable = rig.command(0x200c, [1, 0])
        #expect(succeeded(enable, opcode: 0x200c))
        #expect(rig.radio.neededCount == 1)
        #expect(scanCalls(rig) == [.scanning(true, allowDuplicates: true)])
    }

    @Test func aCreateConnectionWhileThePowerIsUnknownAsksOnceIsAnsweredAtOnceAndConnectsOnceAfterOn() {
        let rig = lazyRig(nil)
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(1)))
        let events = rig.command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key)))
        #expect(rig.radio.neededCount == 1)
        #expect(succeeded(events, opcode: 0x200d, status: true))
        #expect(!rig.radio.calls.contains(.connect(box.key)))
        rig.bridge.radioPower(.on)
        rig.settle()
        #expect(rig.radio.calls.filter { $0 == .connect(box.key) }.count == 1)
        #expect(rig.takeEvents().compactMap(BridgeRig.connectionHandle).count == 1)
    }

    @Test func aCreateConnectionToAPeerNeverHeardAsksForTheRadioToLearnIt() {
        let rig = lazyRig(nil)
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(2)), heard: false)
        rig.command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key)))
        #expect(rig.radio.neededCount == 1)
        #expect(scanCalls(rig).isEmpty)
        rig.bridge.radioPower(.on)
        rig.settle()
        #expect(scanCalls(rig).first == .scanning(true, allowDuplicates: false))
        #expect(rig.radio.calls.filter { $0 == .connect(box.key) }.count == 1)
    }

    @Test func tenTogglesAndCreatesWhilePendingAskOnce() {
        let rig = lazyRig(nil)
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(3)))
        let address = BridgeRig.address(of: box.key)
        for _ in 0..<10 {
            rig.command(0x200b, scanParameters())
            rig.command(0x200c, [1, 0])
            rig.command(0x200c, [0, 0])
            rig.command(0x200d, BluetoothRig.createConnection(peer: address))
            rig.command(0x200e)
        }
        #expect(rig.radio.neededCount == 1)
        // Reset and a new stream do not make the bridge ask again, and nothing was asked of the radio.
        rig.command(0x0c03)
        rig.reopen()
        rig.command(0x200b, scanParameters())
        rig.command(0x200c, [1, 0])
        #expect(rig.radio.neededCount == 1)
        #expect(rig.radio.calls.isEmpty)
    }

    @Test func aRadioThatIsOffUnauthorizedOrUnsupportedIsAskedNothingUntilItIsOn() {
        for power in [RadioPower.off, .unauthorized, .unsupported] {
            let rig = lazyRig(power)
            let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(4)))
            rig.command(0x200b, scanParameters())
            rig.command(0x200c, [1, 0])
            rig.command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key)))
            rig.settle()
            rig.advance(milliseconds: 60_000)
            #expect(rig.radio.neededCount == 1)
            #expect(rig.radio.calls.isEmpty)
            // It is told once, and not again when the guest tries again.
            rig.command(0x200c, [0, 0])
            rig.command(0x200c, [1, 0])
            #expect(rig.radio.neededCount == 1)
            rig.bridge.radioPower(.on)
            rig.settle()
            #expect(scanCalls(rig) == [.scanning(true, allowDuplicates: true)])
            #expect(rig.radio.calls.filter { $0 == .connect(box.key) }.count == 1)
        }
    }
}
