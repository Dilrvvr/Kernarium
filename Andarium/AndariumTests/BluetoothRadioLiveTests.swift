// SPDX-License-Identifier: GPL-2.0-or-later
#if ANDARIUM_BLUETOOTH

import AndariumCore
import CoreBluetooth
import Foundation
import Testing
@testable import Andarium

/// The Live radio's own glue, with the one Core Bluetooth object a test can have (a central manager as the parameter of
/// a delegate callback). No guest, no peripheral and no radio is involved.
struct BluetoothRadioLiveTests {
    private final class Listener: BluetoothRadioEvents {
        var told: [String] = []
        var inside = false
        var tellingInsideACallback = 0

        func radioPower(_ power: RadioPower) {
            told.append("power \(power)")
            if inside { tellingInsideACallback += 1 }
        }
        func radioAdvertisement(_ advertisement: Advertisement) {}
        func radioConnected(_ peer: PeerKey, _ operation: RadioOperation) {}
        func radioConnectFailed(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError) {}
        func radioDisconnected(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError?) {}
        func radioDiscovered(_ peer: PeerKey, _ operation: RadioOperation, _ result: Result<AttributeTree, RadioError>) {}
        func radioServicesChanged(_ peer: PeerKey) {}
        func radioValue(_ peer: PeerKey, _ attribute: AttributeID, _ result: Result<[UInt8], RadioError>) {}
        func radioWrote(_ peer: PeerKey, _ attribute: AttributeID, _ error: RadioError?) {}
        func radioNotifyState(_ peer: PeerKey, _ characteristic: AttributeID, _ error: RadioError?) {}
        func radioReadyToWriteWithoutResponse(_ peer: PeerKey) {}
        func radioRSSI(_ peer: PeerKey, _ rssi: Int8) {}
    }

    /// A callback of Core Bluetooth (the manager's state, which the Simulator reports as it is: not supported) says
    /// nothing to the bridge until it has returned: what the bridge answers is a call at the radio, and it is not
    /// made from inside Core Bluetooth's own callback.
    @Test func aCallbackOfCoreBluetoothSaysNothingToTheBridgeInsideItself() async throws {
        let queue = DispatchQueue(label: "andarium-test-radio-live")
        let radio = CoreBluetoothRadio(queue: queue, clock: { 0 })
        let listener = Listener()
        queue.sync { radio.events = listener }
        // The manager is only the callback's argument: the radio does not hold it, and it has no delegate.
        let central = CBCentralManager(delegate: nil, queue: queue)
        var waited = 0
        while central.state == .unknown, waited < 100 {
            try await Task.sleep(nanoseconds: 50_000_000)
            waited += 1
        }
        try #require(central.state != .unknown, "the system reported no state for a manager")
        queue.sync {
            listener.inside = true
            radio.centralManagerDidUpdateState(central)
            listener.inside = false
            #expect(listener.told.isEmpty, "the bridge was told inside the callback")
        }
        // The pass the callback posted runs after it.
        queue.sync {}
        queue.sync {}
        #expect(listener.told.count == 1)
        #expect(listener.tellingInsideACallback == 0)
        queue.sync { radio.releaseRadio() }
    }
}

#endif
