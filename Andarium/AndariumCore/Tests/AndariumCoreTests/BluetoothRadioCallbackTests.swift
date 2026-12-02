// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// Which object's callback a connection belongs to: the Live radio keeps one object per peripheral key and replaces
/// it by a newer one when nothing uses it, and a callback of the object it let go of (a disconnected state long
/// after) must not end, fail or complete the connect that the kept object has. The table and the attribution are the
/// Live radio's own; `Radio` makes the same three delegate callbacks over them as `CoreBluetoothRadio` does.
struct BluetoothRadioCallbackTests {
    private final class Object {
        var state = RadioPeripheralState.disconnected
    }

    private let key = PeerKey(bytes: [1])
    private func op(_ number: UInt64) -> RadioOperation { RadioOperation(raw: number) }

    private final class Clock {
        var now: UInt64 = 100 * BluetoothLimits.nanosecondsPerSecond
        func advance(seconds: Double) { now += UInt64(seconds * 1000) * BluetoothLimits.nanosecondsPerMillisecond }
    }

    private struct Radio {
        let clock = Clock()
        let key: PeerKey
        var table = PeripheralTable<Object>()
        var attribution: RadioAttribution
        /// The objects the radio asked Core Bluetooth to end the connection of.
        var cancelled: [Object] = []

        init(key: PeerKey) {
            self.key = key
            let clock = self.clock
            attribution = RadioAttribution(clock: { clock.now })
            attribution.powerOn()
        }

        /// What the attribution has to say, taken.
        mutating func said() -> [RadioAttribution.Report] { attribution.takeReports() }

        mutating func remember(_ object: Object) -> Bool {
            let key = self.key
            let attribution = self.attribution
            return table.remember(
                object, for: key, at: clock.now, limit: 8,
                isIdle: { key, object in object.state == .disconnected && !attribution.isBusy(key) }
            ).kept
        }

        private mutating func perform(_ actions: [RadioAttribution.Action], callback: Object? = nil) {
            for action in actions {
                switch action {
                case .connectPeripheral:
                    table.object(for: key)?.state = .connecting
                case .cancelPeripheralConnection:
                    if let object = table.cancelTarget(for: key, callback: callback) { cancelled.append(object) }
                case .startChain, .abandonChain:
                    break
                }
            }
        }

        mutating func connect(_ operation: RadioOperation) {
            let state = table.object(for: key)?.state ?? .disconnected
            perform(attribution.connect(key, operation, state: state))
        }

        mutating func cancelConnect(_ operation: RadioOperation) { perform(attribution.cancelConnect(key, operation)) }

        mutating func tick() { perform(attribution.tick()) }

        // The delegate callbacks, as `CoreBluetoothRadio` makes them.

        mutating func didConnect(_ object: Object) {
            object.state = .connected
            guard table.isKept(object, for: key) else {
                cancelled.append(object)
                return
            }
            perform(attribution.didConnect(key), callback: object)
        }

        mutating func didFailToConnect(_ object: Object) {
            object.state = .disconnected
            guard table.isKept(object, for: key) else { return }
            perform(attribution.didFailToConnect(key, .connectionFailed))
        }

        mutating func didDisconnect(_ object: Object) {
            object.state = .disconnected
            guard table.isKept(object, for: key) else { return }
            perform(attribution.didDisconnect(key, .connectionTimeout, state: .disconnected))
        }
    }

    /// The object A that connected and was ended by the bridge, whose end Core Bluetooth never reported, so that the
    /// attribution let it go after `radioEndWait`; then the object B that took its place and is being connected.
    private func replacedAndConnecting() -> (radio: Radio, a: Object, b: Object) {
        var radio = Radio(key: key)
        let a = Object()
        let keptA = radio.remember(a)
        #expect(keptA)
        radio.connect(op(1))
        radio.didConnect(a)
        _ = radio.said()
        radio.cancelConnect(op(1))
        radio.clock.advance(seconds: 3)
        radio.tick()
        // A says nothing: the system's own object for the peripheral is now another one.
        a.state = .disconnected
        let b = Object()
        let keptB = radio.remember(b)
        #expect(keptB)
        #expect(radio.table.object(for: key) === b)
        radio.clock.advance(seconds: 2)
        radio.connect(op(2))
        return (radio, a, b)
    }

    @Test func aDisconnectedStateOfTheReplacedObjectDoesNotFailTheConnectTheKeptOneMade() {
        var (radio, a, b) = replacedAndConnecting()
        radio.didConnect(b)
        // B's success waits to be said; A's late disconnection arrives.
        radio.didDisconnect(a)
        let said = radio.said()
        #expect(said == [.connected(key, op(2))])
        #expect(radio.attribution.isConnected(key))
        #expect(radio.cancelled.last !== b)
    }

    @Test func aDisconnectedStateOfTheReplacedObjectDoesNotEndTheConnectionTheBridgeHasTaken() {
        var (radio, a, b) = replacedAndConnecting()
        radio.didConnect(b)
        let first = radio.said()
        #expect(first == [.connected(key, op(2))])
        radio.didDisconnect(a)
        let late = radio.said()
        #expect(late.isEmpty)
        #expect(radio.attribution.isConnected(key))
        // B's own disconnection does end it.
        radio.didDisconnect(b)
        let own = radio.said()
        #expect(own == [.disconnected(key, op(2), .connectionTimeout)])
    }

    @Test func aFailureOfTheReplacedObjectDoesNotFailTheConnectTheKeptOneIsMaking() {
        var (radio, a, b) = replacedAndConnecting()
        radio.didFailToConnect(a)
        let late = radio.said()
        #expect(late.isEmpty)
        radio.didConnect(b)
        let own = radio.said()
        #expect(own == [.connected(key, op(2))])
    }

    @Test func aConnectionOfTheReplacedObjectIsNotTheKeptOnesSuccessAndIsEnded() {
        var (radio, a, b) = replacedAndConnecting()
        radio.didConnect(a)
        // The connect the bridge asked for is B's, still being made; A's connection is nobody's and is ended on A.
        let late = radio.said()
        #expect(late.isEmpty)
        #expect(!radio.attribution.isConnected(key))
        #expect(radio.cancelled.last === a)
        radio.didConnect(b)
        let own = radio.said()
        #expect(own == [.connected(key, op(2))])
    }

    @Test func theCallbacksOfTheKeptObjectAreTheAttributionsAsBefore() {
        // The reversed order: the callback comes while the object is the kept one, before anything replaced it.
        var radio = Radio(key: key)
        let a = Object()
        let kept = radio.remember(a)
        #expect(kept)
        radio.connect(op(1))
        radio.didConnect(a)
        let connected = radio.said()
        #expect(connected == [.connected(key, op(1))])
        radio.didDisconnect(a)
        let disconnected = radio.said()
        #expect(disconnected == [.disconnected(key, op(1), .connectionTimeout)])
        radio.clock.advance(seconds: 2)
        radio.connect(op(2))
        radio.didFailToConnect(a)
        let failed = radio.said()
        #expect(failed == [.connectFailed(key, op(2), .connectionFailed)])
    }

    @Test func anObjectNoLongerInTheTableOwnsNoCallback() {
        var radio = Radio(key: key)
        let a = Object()
        // Never kept, or let go of (the table's limit, the system's invalidation): its callbacks are nobody's.
        #expect(!radio.table.isKept(a, for: key))
        let kept = radio.remember(a)
        #expect(kept)
        #expect(radio.table.isKept(a, for: key))
        #expect(!radio.table.isKept(a, for: PeerKey(bytes: [2])))
        _ = radio.table.removeAll()
        #expect(!radio.table.isKept(a, for: key))
        radio.didConnect(a)
        #expect(radio.cancelled.last === a)
        let said = radio.said()
        #expect(said.isEmpty)
    }
}
