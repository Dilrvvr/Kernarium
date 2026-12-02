// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// Which operation each callback of Core Bluetooth answers, as `RadioAttribution` decides it: a pure type, driven here
/// by scripted bridge calls and callbacks on a fake clock.
struct BluetoothRadioAttributionTests {
    private typealias Action = RadioAttribution.Action
    private typealias Report = RadioAttribution.Report
    private static let second = BluetoothLimits.nanosecondsPerSecond
    private let second = BluetoothLimits.nanosecondsPerSecond

    private final class Clock {
        var now: UInt64 = 100 * BluetoothLimits.nanosecondsPerSecond
    }

    private struct Rig {
        let clock = Clock()
        var attribution: RadioAttribution

        init(on: Bool = true) {
            let clock = self.clock
            attribution = RadioAttribution(clock: { clock.now })
            if on { attribution.powerOn() }
        }

        mutating func advance(_ seconds: Double) {
            clock.now += Rig.ns(seconds)
        }

        static func ns(_ seconds: Double) -> UInt64 { UInt64((seconds * 1000).rounded()) * BluetoothLimits.nanosecondsPerMillisecond }

        mutating func tick() -> [Action] { attribution.tick() }

        /// The time passes, and `tick` runs when it is due.
        mutating func wait(_ seconds: Double) -> [Action] {
            advance(seconds)
            return attribution.tick()
        }
    }

    private func peer(_ number: UInt8) -> PeerKey { PeerKey(bytes: [number]) }
    private func op(_ number: UInt64) -> RadioOperation { RadioOperation(raw: number) }
    private func tree() -> AttributeTree { AttributeTree(peerName: nil, services: []) }

    // MARK: Live answers

    @Test func aCancelAfterAReportedSuccessEndsTheConnectionAndSaysNothingMore() {
        var rig = Rig()
        #expect(rig.attribution.connect(peer(1), op(1), state: .disconnected) == [.connectPeripheral(peer(1))])
        #expect(rig.attribution.didConnect(peer(1)).isEmpty)
        #expect(rig.attribution.takeReports() == [.connected(peer(1), op(1))])
        #expect(rig.attribution.cancelConnect(peer(1), op(1)) == [.cancelPeripheralConnection(peer(1))])
        // Core Bluetooth then reports the disconnection of what was ended: nobody is told.
        #expect(rig.attribution.didDisconnect(peer(1), nil, state: .disconnected).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
        #expect(rig.attribution.didDisconnect(peer(1), .peripheralDisconnected, state: .disconnected).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
    }

    @Test func aReportTheBridgeHasNotTakenIsWithdrawnWhenItsOperationEnds() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        // The bridge cancels before the radio posted what it says of the connect: nothing is said under it.
        _ = rig.attribution.cancelConnect(peer(1), op(1))
        #expect(rig.attribution.takeReports().isEmpty)
        _ = rig.attribution.connect(peer(2), op(2), state: .disconnected)
        _ = rig.attribution.didFailToConnect(peer(2), .connectionFailed)
        _ = rig.attribution.disconnect(peer(2), op(2))
        #expect(rig.attribution.takeReports().isEmpty)
    }

    @Test func aConnectAndItsOutcomeAreSaidOnceEach() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.didFailToConnect(peer(1), .connectionFailed)
        #expect(rig.attribution.takeReports() == [.connected(peer(1), op(1))])
        _ = rig.attribution.didDisconnect(peer(1), .connectionTimeout, state: .disconnected)
        _ = rig.attribution.didDisconnect(peer(1), .connectionTimeout, state: .disconnected)
        #expect(rig.attribution.takeReports() == [.disconnected(peer(1), op(1), .connectionTimeout)])
    }

    @Test func aFailedConnectEndsItsOperation() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didFailToConnect(peer(1), .connectionTimeout)
        #expect(rig.attribution.takeReports() == [.connectFailed(peer(1), op(1), .connectionTimeout)])
        // A cancel of what has ended is nothing, and so is a late callback.
        #expect(rig.attribution.cancelConnect(peer(1), op(1)).isEmpty)
        #expect(rig.attribution.didConnect(peer(1)) == [.cancelPeripheralConnection(peer(1))])
        #expect(rig.attribution.takeReports().isEmpty)
    }

    // MARK: Attribution

    @Test func aPeripheralIsBusyWhileTheAttributionHoldsSomethingForIt() {
        var rig = Rig()
        #expect(!rig.attribution.isBusy(peer(1)))
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        #expect(rig.attribution.isBusy(peer(1)))
        #expect(!rig.attribution.isBusy(peer(2)))
        _ = rig.attribution.didConnect(peer(1))
        #expect(rig.attribution.isBusy(peer(1)))
        _ = rig.attribution.cancelConnect(peer(1), op(1))
        // An end in progress holds it until Core Bluetooth says it is over.
        #expect(rig.attribution.isBusy(peer(1)))
        _ = rig.attribution.didDisconnect(peer(1), nil, state: .disconnected)
        _ = rig.wait(5)
        #expect(!rig.attribution.isBusy(peer(1)))
    }

    @Test func aCancelOfAHeldConnectMakesNoCoreBluetoothCall() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        #expect(rig.attribution.cancelConnect(peer(1), op(1)) == [.cancelPeripheralConnection(peer(1))])
        // The next connect waits behind the end in progress.
        #expect(rig.attribution.connect(peer(1), op(2), state: .disconnected).isEmpty)
        #expect(rig.attribution.cancelConnect(peer(1), op(2)).isEmpty)
        #expect(rig.attribution.didFailToConnect(peer(1), .connectionFailed).isEmpty)
        #expect(rig.wait(5).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
        // Nothing is left of the peripheral once the second of spacing is over.
        #expect(rig.attribution.stateCount == 0)
        #expect(rig.attribution.counters.connectsIssued == 1)
    }

    @Test func aSuccessThatWaitsToBeSaidIsAFailedCreateWhenItsDisconnectComes() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.didDisconnect(peer(1), .connectionTimeout, state: .disconnected)
        #expect(rig.attribution.takeReports() == [.connectFailed(peer(1), op(1), .connectionTimeout)])
        // A disconnection that says no reason is a failure all the same.
        _ = rig.attribution.connect(peer(2), op(2), state: .disconnected)
        _ = rig.attribution.didConnect(peer(2))
        _ = rig.attribution.didDisconnect(peer(2), nil, state: .disconnected)
        #expect(rig.attribution.takeReports() == [.connectFailed(peer(2), op(2), .connectionFailed)])
    }

    @Test func aSuccessAlreadySaidIsFollowedByItsDisconnection() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        #expect(rig.attribution.takeReports() == [.connected(peer(1), op(1))])
        _ = rig.attribution.didDisconnect(peer(1), .connectionTimeout, state: .disconnected)
        #expect(rig.attribution.takeReports() == [.disconnected(peer(1), op(1), .connectionTimeout)])
    }

    @Test func theSuccessOfAnotherPeerOrOfTheSamePeersLaterConnectIsNotWithdrawn() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.connect(peer(2), op(2), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.didConnect(peer(2))
        _ = rig.attribution.didDisconnect(peer(1), .connectionTimeout, state: .disconnected)
        // The success of the other peer keeps its place; the first peer's create failed.
        #expect(rig.attribution.takeReports() == [.connected(peer(2), op(2)), .connectFailed(peer(1), op(1), .connectionTimeout)])
        // The same peer connects again after the failure: its success is its own.
        _ = rig.attribution.connect(peer(1), op(3), state: .disconnected)
        _ = rig.wait(1.5)
        _ = rig.attribution.didConnect(peer(1))
        #expect(rig.attribution.takeReports() == [.connected(peer(1), op(3))])
    }

    @Test func anEventOfALinkWhoseDisconnectionWaitsIsNotQueuedBehindIt() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeNext()
        _ = rig.attribution.didDisconnect(peer(1), .connectionTimeout, state: .disconnected)
        // A refusal the radio makes of a call the bridge made before it heard of the loss.
        rig.attribution.post(.value(peer(1), AttributeID(raw: 1), .failure(.other)))
        rig.attribution.post(.rssi(peer(1), -40))
        // What is no link's, and another link's, is queued as it was.
        rig.attribution.post(.advertisement(Advertisement(peer: peer(1))))
        rig.attribution.post(.rssi(peer(2), -40))
        var said: [RadioOutgoing] = []
        while let next = rig.attribution.takeNext() { said.append(next) }
        #expect(said == [
            .report(.disconnected(peer(1), op(1), .connectionTimeout)), .event(.advertisement(Advertisement(peer: peer(1)))),
            .event(.rssi(peer(2), -40)),
        ])
    }

    @Test func anEventOfALinkIsNotQueuedWhileThePowerIsOffOrAfterItLeft() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeNext()
        _ = rig.attribution.powerLeftOn()
        rig.attribution.post(.power(.off))
        rig.attribution.post(.wrote(peer(1), AttributeID(raw: 1), .other))
        #expect(rig.attribution.takeNext() == .event(.power(.off)))
        #expect(rig.attribution.takeNext() == nil)
        // The power returns: a link's event is queued again.
        rig.attribution.powerOn()
        rig.attribution.post(.rssi(peer(1), -40))
        #expect(rig.attribution.takeNext() == .event(.rssi(peer(1), -40)))
    }

    @Test func aDidConnectNobodyOwnsIsEndedByTheRadioAndReportsNothing() {
        var rig = Rig()
        #expect(rig.attribution.didConnect(peer(1)) == [.cancelPeripheralConnection(peer(1))])
        #expect(rig.attribution.takeReports().isEmpty)
        #expect(rig.attribution.counters.ownerlessConnectionsEnded == 1)
        // What Core Bluetooth says of the end is nobody's either.
        #expect(rig.attribution.didDisconnect(peer(1), nil, state: .disconnected).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
    }

    @Test func aDidDisconnectWhileTheStateIsConnectedIsIgnored() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        // The end of an earlier connection, with the peripheral connected again: the current one stands.
        #expect(rig.attribution.didDisconnect(peer(1), .peripheralDisconnected, state: .connected).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
        #expect(rig.attribution.counters.disconnectsIgnoredAsStale == 1)
        #expect(rig.attribution.didDisconnect(peer(1), .peripheralDisconnected, state: .disconnected).isEmpty)
        #expect(rig.attribution.takeReports() == [.disconnected(peer(1), op(1), .peripheralDisconnected)])
        #expect(rig.attribution.counters.disconnectsByState[.connected] == 1)
        #expect(rig.attribution.counters.disconnectsByState[.disconnected] == 1)
    }

    @Test func aConnectBehindAConnectionStillBeingEndedIsHeldAtMostTwoSeconds() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        _ = rig.attribution.cancelConnect(peer(1), op(1))
        rig.advance(0.1)
        #expect(rig.attribution.connect(peer(1), op(2), state: .connected).isEmpty)
        #expect(rig.wait(1.7).isEmpty)
        // Two seconds after the cancel Core Bluetooth has said nothing: the end is taken as done.
        #expect(rig.wait(0.21) == [.connectPeripheral(peer(1))])
        #expect(rig.attribution.counters.holdsReleasedByTimer == 1)
        _ = rig.attribution.didConnect(peer(1))
        #expect(rig.attribution.takeReports() == [.connected(peer(1), op(2))])
    }

    @Test(arguments: [true, false])
    func aCallbackDuringTheHoldEndsTheOldOperationSilentlyAndIssuesTheHeldOne(failure: Bool) {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        _ = rig.attribution.cancelConnect(peer(1), op(1))
        rig.advance(0.1)
        _ = rig.attribution.connect(peer(1), op(2), state: .connected)
        rig.advance(0.2)
        if failure {
            #expect(rig.attribution.didFailToConnect(peer(1), .connectionFailed).isEmpty)
        } else {
            #expect(rig.attribution.didDisconnect(peer(1), nil, state: .disconnected).isEmpty)
        }
        // Its spacing is still to pass: a second after the cancel.
        #expect(rig.attribution.takeReports().isEmpty)
        #expect(rig.wait(0.6).isEmpty)
        #expect(rig.wait(0.2) == [.connectPeripheral(peer(1))])
        #expect(rig.attribution.counters.holdsReleasedByTimer == 0)
        _ = rig.attribution.didConnect(peer(1))
        #expect(rig.attribution.takeReports() == [.connected(peer(1), op(2))])
    }

    @Test func aCancelThenALateDidConnectWhileTheSecondConnectIsHeldIsReportedUnderTheSecond() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.cancelConnect(peer(1), op(1))
        _ = rig.attribution.connect(peer(1), op(2), state: .disconnected)
        #expect(rig.attribution.didConnect(peer(1)).isEmpty)
        #expect(rig.attribution.takeReports() == [.connected(peer(1), op(2))])
        let counters = rig.attribution.counters
        #expect(counters.cancelsOfConnecting == 1)
        #expect(counters.afterCancelConnected == 1)
        // The connection is op2's: its end is reported under it.
        _ = rig.attribution.didDisconnect(peer(1), .connectionTimeout, state: .disconnected)
        #expect(rig.attribution.takeReports() == [.disconnected(peer(1), op(2), .connectionTimeout)])
    }

    @Test func aFailureAfterACancelEndsTheCancelledOneAndTheNextConnectGoesOn() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.cancelConnect(peer(1), op(1))
        _ = rig.attribution.connect(peer(1), op(2), state: .disconnected)
        rig.advance(0.4)
        #expect(rig.attribution.didFailToConnect(peer(1), .connectionFailed).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
        #expect(rig.wait(0.7) == [.connectPeripheral(peer(1))])
        let counters = rig.attribution.counters
        #expect(counters.afterCancelFailed == 1)
        #expect(counters.failuresAfterCancel[.connectionFailed] == 1)
        #expect(counters.longestAfterCancelMilliseconds == 400)
    }

    @Test func silenceAfterACancelIsCounted() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.cancelConnect(peer(1), op(1))
        _ = rig.wait(2.1)
        #expect(rig.attribution.counters.afterCancelNothing == 1)
        #expect(rig.attribution.stateCount == 0)
    }

    @Test func aSecondConnectWithoutAnEndTakesWhatStandsAndTheFirstIsOver() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        // Asked again for the same peripheral: no second connect at Core Bluetooth.
        #expect(rig.attribution.connect(peer(1), op(2), state: .connecting).isEmpty)
        _ = rig.attribution.didConnect(peer(1))
        #expect(rig.attribution.takeReports() == [.connected(peer(1), op(2))])
        #expect(rig.attribution.counters.connectsIssued == 1)
    }

    // MARK: Power and adoption

    @Test func leavingOnEndsEveryOperationSilentlyAndALaterConnectAdopts() {
        var rig = Rig()
        for number in 1...3 { _ = rig.attribution.connect(peer(UInt8(number)), op(UInt64(number)), state: .disconnected) }
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.didConnect(peer(2))
        _ = rig.attribution.takeReports()
        // Peer 1 is connected, peer 2 too (with a discovery), peer 3 is connecting.
        #expect(rig.attribution.discover(peer(2), op(20)) == [.startChain(peer(2))])
        #expect(rig.attribution.powerLeftOn() == [.abandonChain(peer(2))])
        #expect(rig.attribution.takeReports().isEmpty)
        let counters = rig.attribution.counters
        #expect(counters.powerLeaves == 1)
        #expect(counters.connectionsAtPowerLeave == 2)
        #expect(counters.pendingConnectsAtPowerLeave == 1)
        // The bridge's calls for what ended say nothing, and nothing reaches Core Bluetooth while the power is off.
        #expect(rig.attribution.cancelConnect(peer(1), op(1)).isEmpty)
        #expect(rig.attribution.connect(peer(4), op(4), state: .disconnected).isEmpty)
        #expect(rig.attribution.didDisconnect(peer(1), nil, state: .disconnected).isEmpty)
        #expect(rig.attribution.didFailToConnect(peer(3), .connectionFailed).isEmpty)
        #expect(rig.attribution.counters.disconnectsWhileOff == 1)
        #expect(rig.attribution.counters.failedConnectsWhileOff == 1)
        rig.attribution.powerOn()
        _ = rig.wait(2)
        let before = rig.attribution.counters
        // What Core Bluetooth still has is taken: connected at once, pending without a second connect.
        #expect(rig.attribution.connect(peer(2), op(12), state: .connected).isEmpty)
        #expect(rig.attribution.takeReports() == [.connected(peer(2), op(12))])
        #expect(rig.attribution.connect(peer(3), op(13), state: .connecting).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
        _ = rig.attribution.didConnect(peer(3))
        #expect(rig.attribution.takeReports() == [.connected(peer(3), op(13))])
        // A connection that is being ended is waited for, and anything else is a connect.
        #expect(rig.attribution.connect(peer(5), op(15), state: .disconnecting).isEmpty)
        #expect(rig.attribution.didDisconnect(peer(5), nil, state: .disconnected) == [.connectPeripheral(peer(5))])
        #expect(rig.attribution.connect(peer(6), op(16), state: .disconnected) == [.connectPeripheral(peer(6))])
        let adopted = rig.attribution.counters
        #expect(adopted.adoptedConnected - before.adoptedConnected == 1)
        #expect(adopted.adoptedConnecting - before.adoptedConnecting == 1)
        #expect(adopted.adoptedBeingEnded - before.adoptedBeingEnded == 1)
        #expect(adopted.adoptedNew - before.adoptedNew == 1)
    }

    @Test func aConnectAskedWhileThePowerIsOffIsNotAnOperation() {
        var rig = Rig(on: false)
        #expect(rig.attribution.connect(peer(1), op(1), state: .disconnected).isEmpty)
        #expect(rig.attribution.discover(peer(1), op(2)).isEmpty)
        rig.attribution.powerOn()
        #expect(rig.attribution.didConnect(peer(1)) == [.cancelPeripheralConnection(peer(1))])
        #expect(rig.attribution.takeReports().isEmpty)
    }

    // MARK: Spacing

    @Test func tenConnectCancelPairsToOnePeripheralInASecondMakeAtMostOneConnect() {
        var rig = Rig()
        var connects = 0
        var cancels = 0
        for number in 1...10 {
            for action in rig.attribution.connect(peer(1), op(UInt64(number)), state: .disconnected) where action == .connectPeripheral(peer(1)) {
                connects += 1
            }
            rig.advance(0.05)
            for action in rig.attribution.cancelConnect(peer(1), op(UInt64(number))) where action == .cancelPeripheralConnection(peer(1)) {
                cancels += 1
            }
            rig.advance(0.05)
            if number % 3 == 0 { _ = rig.attribution.didFailToConnect(peer(1), .connectionFailed) }
        }
        #expect(connects == 1)
        #expect(cancels == 1)
        #expect(rig.attribution.takeReports().isEmpty)
    }

    @Test func aConnectIsMadeNoSoonerThanASecondAfterTheLastCallForThePeripheral() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didFailToConnect(peer(1), .connectionFailed)
        _ = rig.attribution.takeReports()
        rig.advance(0.4)
        #expect(rig.attribution.connect(peer(1), op(2), state: .disconnected).isEmpty)
        #expect(rig.attribution.nextDeadline == rig.clock.now + Rig.ns(0.6))
        #expect(rig.wait(0.5).isEmpty)
        #expect(rig.wait(0.11) == [.connectPeripheral(peer(1))])
        #expect(rig.attribution.counters.connectsHeldBySpacing == 1)
    }

    @Test func twentyPeripheralsAtOnceMakeAtMostEightConnectsInAnySecond() {
        var rig = Rig()
        var times: [UInt64] = []
        func note(_ actions: [Action]) {
            for action in actions {
                if case .connectPeripheral = action { times.append(rig.clock.now) }
            }
        }
        for number in 1...20 { note(rig.attribution.connect(peer(UInt8(number)), op(UInt64(number)), state: .disconnected)) }
        #expect(times.count == 8)
        for _ in 0..<40 {
            note(rig.wait(0.25))
            // Every connect found its peripheral: they do not stay pending.
            for number in 1...20 { _ = rig.attribution.didFailToConnect(peer(UInt8(number)), .connectionFailed) }
            _ = rig.attribution.takeReports()
            note(rig.tick())
        }
        #expect(times.count == 20)
        for time in times { #expect(times.filter { $0 >= time && $0 - time < second }.count <= BluetoothLimits.radioConnectsPerSecond) }
    }

    @Test func theStateOfAThousandPeripheralsAskedAndEndedReturnsToEmpty() {
        var rig = Rig()
        for number in 0..<1000 {
            let key = PeerKey(bytes: [UInt8(number & 0xff), UInt8(number >> 8)])
            _ = rig.attribution.connect(key, op(UInt64(number + 1)), state: .disconnected)
            _ = rig.attribution.cancelConnect(key, op(UInt64(number + 1)))
            _ = rig.attribution.didDisconnect(key, nil, state: .disconnected)
            rig.advance(0.01)
            _ = rig.attribution.discover(key, op(UInt64(5000 + number)))
            _ = rig.attribution.didConnect(key)
            _ = rig.attribution.cancelConnect(key, op(UInt64(number + 1)))
            _ = rig.attribution.didDisconnect(key, nil, state: .disconnected)
        }
        _ = rig.wait(3)
        _ = rig.wait(3)
        _ = rig.attribution.takeReports()
        #expect(rig.attribution.stateCount == 0)
        #expect(rig.attribution.nextDeadline == nil)
    }

    // MARK: Discovery

    @Test func twoDiscoveryRequestsAreSerialized() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        #expect(rig.attribution.discover(peer(1), op(10)) == [.startChain(peer(1))])
        #expect(rig.attribution.discover(peer(1), op(11)).isEmpty)
        // The first chain ends: its answer, then the held one starts.
        #expect(rig.attribution.chainEnded(peer(1), .success(tree())) == [.startChain(peer(1))])
        #expect(rig.attribution.takeReports() == [.discovered(peer(1), op(10), .success(tree()))])
        #expect(rig.attribution.chainEnded(peer(1), .failure(.att(0x0a))).isEmpty)
        #expect(rig.attribution.takeReports() == [.discovered(peer(1), op(11), .failure(.att(0x0a)))])
        // Nothing runs: an answer nobody waits for is dropped.
        #expect(rig.attribution.chainEnded(peer(1), .success(tree())).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
    }

    @Test func aChainAbandonedAfterTwentySecondsIsFailedUnderItsOwnOperationThenTheHeldOneStarts() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        _ = rig.attribution.discover(peer(1), op(10))
        rig.advance(5)
        _ = rig.attribution.discover(peer(1), op(11))
        #expect(rig.wait(14.9).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
        #expect(rig.attribution.nextDeadline == rig.clock.now + Rig.ns(0.1))
        #expect(rig.wait(0.2) == [.abandonChain(peer(1)), .startChain(peer(1))])
        #expect(rig.attribution.takeReports() == [.discovered(peer(1), op(10), .failure(.other))])
        // The held chain has its own twenty seconds.
        #expect(rig.wait(19.9).isEmpty)
        #expect(rig.wait(0.2) == [.abandonChain(peer(1))])
        #expect(rig.attribution.takeReports() == [.discovered(peer(1), op(11), .failure(.other))])
        #expect(rig.attribution.counters.chainsAbandoned == 2)
    }

    @Test func aDisconnectDuringAChainFailsThatChainAndWhatWaitedForIt() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        _ = rig.attribution.discover(peer(1), op(10))
        _ = rig.attribution.discover(peer(1), op(11))
        #expect(rig.attribution.didDisconnect(peer(1), .connectionTimeout, state: .disconnected) == [.abandonChain(peer(1))])
        // The discoveries are answered while the bridge still has them, and the disconnection that ends the link comes
        // last: nothing is said under an operation that ended with the link after its report.
        #expect(
            rig.attribution.takeReports() == [
                .discovered(peer(1), op(10), .failure(.connectionTimeout)),
                .discovered(peer(1), op(11), .failure(.peripheralDisconnected)),
                .disconnected(peer(1), op(1), .connectionTimeout),
            ])
        // A discovery for a peripheral that is not connected is answered failed at once.
        #expect(rig.attribution.discover(peer(1), op(12)).isEmpty)
        #expect(rig.attribution.takeReports() == [.discovered(peer(1), op(12), .failure(.peripheralDisconnected))])
    }

    @Test func aDiscoveryAskedWhileTheDisconnectionWaitsToBeSaidIsNotAnswered() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        _ = rig.attribution.didDisconnect(peer(1), nil, state: .disconnected)
        // The bridge does not know yet: its discovery goes with the link, which the report ends.
        #expect(rig.attribution.discover(peer(1), op(12)).isEmpty)
        #expect(rig.attribution.takeReports() == [.disconnected(peer(1), op(1), nil)])
        // Once it is said, a discovery of the peripheral is answered failed at once.
        #expect(rig.attribution.discover(peer(1), op(13)).isEmpty)
        #expect(rig.attribution.takeReports() == [.discovered(peer(1), op(13), .failure(.peripheralDisconnected))])
    }

    @Test func whatTheBridgeDoesWithOneItemWithdrawsTheItemsThatFollow() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        _ = rig.attribution.discover(peer(1), op(10))
        _ = rig.attribution.didDisconnect(peer(1), .connectionTimeout, state: .disconnected)
        // The radio says one item and takes the next only after it: the bridge ends the link on the first (it gave up
        // on a discovery that failed), and the disconnection that waited is not said.
        #expect(rig.attribution.takeNext() == .report(.discovered(peer(1), op(10), .failure(.connectionTimeout))))
        _ = rig.attribution.disconnect(peer(1), op(1))
        #expect(rig.attribution.takeNext() == nil)
        #expect(!rig.attribution.hasReports)
    }

    // MARK: What waits to be said

    @Test func theRadiosEventsWaitInOrderWithTheReports() {
        var rig = Rig()
        rig.attribution.post(.power(.on))
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        rig.attribution.post(.rssi(peer(1), -40))
        let advertisement = Advertisement(peer: peer(2))
        rig.attribution.post(.advertisement(advertisement))
        #expect(rig.attribution.hasReports)
        var said: [RadioOutgoing] = []
        while let item = rig.attribution.takeNext() { said.append(item) }
        #expect(
            said == [
                .event(.power(.on)), .report(.connected(peer(1), op(1))), .event(.rssi(peer(1), -40)),
                .event(.advertisement(advertisement)),
            ])
        #expect(!rig.attribution.hasReports)
    }

    @Test func anEventOfALinkGoesWithTheLinkAndNoOtherDoes() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        rig.attribution.post(.value(peer(1), AttributeID(raw: 5), .success([1])))
        rig.attribution.post(.value(peer(2), AttributeID(raw: 6), .success([2])))
        rig.attribution.post(.power(.on))
        rig.attribution.post(.advertisement(Advertisement(peer: peer(1))))
        // The bridge ends the link of peer 1: what its attributes had to say is not said.
        _ = rig.attribution.disconnect(peer(1), op(1))
        var said: [RadioOutgoing] = []
        while let item = rig.attribution.takeNext() { said.append(item) }
        #expect(
            said == [
                .event(.value(peer(2), AttributeID(raw: 6), .success([2]))), .event(.power(.on)),
                .event(.advertisement(Advertisement(peer: peer(1)))),
            ])
    }

    @Test func thePowerLeavingWithdrawsWhatWaitsExceptWhatIsNoLinks() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        rig.attribution.post(.value(peer(1), AttributeID(raw: 5), .success([1])))
        rig.attribution.post(.power(.off))
        rig.attribution.post(.advertisement(Advertisement(peer: peer(3))))
        _ = rig.attribution.powerLeftOn()
        var said: [RadioOutgoing] = []
        while let item = rig.attribution.takeNext() { said.append(item) }
        #expect(said == [.event(.power(.off)), .event(.advertisement(Advertisement(peer: peer(3))))])
    }

    @Test func aConnectTheRadioCannotMakeIsAReportTheBridgeCanWithdraw() {
        var rig = Rig()
        rig.attribution.refuseConnect(peer(1), op(1), .connectionFailed)
        #expect(rig.attribution.takeReports() == [.connectFailed(peer(1), op(1), .connectionFailed)])
        // Cancelled before it is said: not said.
        rig.attribution.refuseConnect(peer(1), op(2), .connectionFailed)
        _ = rig.attribution.cancelConnect(peer(1), op(2))
        #expect(rig.attribution.takeReports().isEmpty)
        // The power leaving ends it too.
        rig.attribution.refuseConnect(peer(2), op(3), .connectionFailed)
        _ = rig.attribution.powerLeftOn()
        #expect(rig.attribution.takeReports().isEmpty)
        // Nothing is said while the power is not on.
        rig.attribution.refuseConnect(peer(2), op(4), .connectionFailed)
        #expect(rig.attribution.takeReports().isEmpty)
    }

    // MARK: A callback that ends nothing

    @Test func aConnectionNobodyWantsNowIsEndedWhenItArrivesAfterTheCancel() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        #expect(rig.attribution.cancelConnect(peer(1), op(1)) == [.cancelPeripheralConnection(peer(1))])
        // The connect that was cancelled while it was connecting succeeds, and nothing took its place: the connection
        // is ended (on the object the callback names), and nobody is told.
        #expect(rig.attribution.didConnect(peer(1)) == [.cancelPeripheralConnection(peer(1))])
        #expect(!rig.attribution.isConnected(peer(1)))
        #expect(rig.attribution.takeReports().isEmpty)
        #expect(rig.attribution.counters.ownerlessConnectionsEnded == 1)
        #expect(rig.attribution.counters.cancelsIssued == 2)
        #expect(rig.attribution.didDisconnect(peer(1), nil, state: .disconnected).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
    }

    @Test func aFailureTheAttributionIgnoresLeavesTheConnectionThatStands() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.cancelConnect(peer(1), op(1))
        _ = rig.wait(2.5)  // the end never came: the hold is over
        _ = rig.attribution.connect(peer(1), op(2), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        #expect(rig.attribution.isConnected(peer(1)))
        // The first connect's failure arrives late: it is nobody's, and the link of the second stands.
        #expect(rig.attribution.didFailToConnect(peer(1), .connectionFailed).isEmpty)
        #expect(rig.attribution.isConnected(peer(1)))
        #expect(rig.attribution.takeReports().isEmpty)
        // A failure of a connect that is outstanding does end what it was.
        _ = rig.attribution.connect(peer(2), op(3), state: .disconnected)
        #expect(!rig.attribution.isConnected(peer(2)))
        _ = rig.attribution.didFailToConnect(peer(2), .connectionFailed)
        #expect(!rig.attribution.isConnected(peer(2)))
        // And the disconnection of the link that stands ends it.
        _ = rig.attribution.didDisconnect(peer(1), nil, state: .disconnected)
        #expect(!rig.attribution.isConnected(peer(1)))
    }

    @Test func theBridgeEndingTheLinkEndsItsDiscoverySilently() {
        var rig = Rig()
        _ = rig.attribution.connect(peer(1), op(1), state: .disconnected)
        _ = rig.attribution.didConnect(peer(1))
        _ = rig.attribution.takeReports()
        _ = rig.attribution.discover(peer(1), op(10))
        _ = rig.attribution.discover(peer(1), op(11))
        #expect(rig.attribution.disconnect(peer(1), op(1)) == [.cancelPeripheralConnection(peer(1)), .abandonChain(peer(1))])
        _ = rig.attribution.didDisconnect(peer(1), nil, state: .disconnected)
        #expect(rig.attribution.takeReports().isEmpty)
        #expect(rig.wait(30).isEmpty)
        #expect(rig.attribution.takeReports().isEmpty)
    }

    // MARK: A seeded walk

    /// A sequence of calls and callbacks that no sane radio sees in this order: no operation is reported twice, none
    /// after it ended, none that was never given, and Core Bluetooth never has two connects or two chains for one
    /// peripheral outstanding.
    @Test(arguments: [0x5eed01, 0x5eed02, 0xc0ffee, 0x0badcab, 0x1234567] as [UInt64], [false, true])
    func aSeededWalkOfTenThousandStepsKeepsEveryObligation(seed: UInt64, lagged: Bool) {
        var random = BluetoothFuzzGenerator(state: seed)
        var rig = Rig()
        let peers = (1...5).map { peer(UInt8($0)) }
        struct Shadow {
            var kind: Kind
            var peer: PeerKey
            var ended = false
            var outcome = false
            var disconnected = false
            var connected = false
            var answered = false
            enum Kind { case connect, discovery }
        }
        var operations: [UInt64: Shadow] = [:]
        var nextOperation: UInt64 = 1
        // What Core Bluetooth has outstanding, as the actions say it.
        var connectOutstanding: Set<PeerKey> = []
        var chainRunning: Set<PeerKey> = []
        var delivered = [0, 0, 0, 0]

        func perform(_ actions: [Action]) {
            for action in actions {
                switch action {
                case .connectPeripheral(let key):
                    #expect(!connectOutstanding.contains(key), "two connects outstanding for one peripheral")
                    connectOutstanding.insert(key)
                case .cancelPeripheralConnection(let key): connectOutstanding.remove(key)
                case .startChain(let key):
                    #expect(!chainRunning.contains(key), "two chains outstanding for one peripheral")
                    chainRunning.insert(key)
                case .abandonChain(let key): chainRunning.remove(key)
                }
            }
            // A lagging radio says what it has one item in three calls: the bridge calls and the callbacks come between.
            guard !lagged || random.next() % 3 == 0 else { return }
            while let item = rig.attribution.takeNext() {
                guard case .report(let report) = item else { continue }
                guard var shadow = operations[report.operation.raw] else {
                    Issue.record("a report under an operation never given")
                    continue
                }
                #expect(!shadow.ended, "a report under an operation that ended")
                switch report {
                case .connected:
                    delivered[0] += 1
                    #expect(shadow.kind == .connect && !shadow.outcome)
                    shadow.outcome = true
                    shadow.connected = true
                case .connectFailed:
                    delivered[1] += 1
                    #expect(shadow.kind == .connect && !shadow.outcome)
                    shadow.outcome = true
                    shadow.ended = true
                case .disconnected:
                    delivered[2] += 1
                    #expect(shadow.kind == .connect && shadow.connected && !shadow.disconnected)
                    shadow.disconnected = true
                    shadow.ended = true
                    // The link's discoveries end with it: nothing is said under one after this report.
                    for (number, other) in operations where other.kind == .discovery && other.peer == report.peer && !other.answered {
                        operations[number]?.ended = true
                    }
                case .discovered:
                    delivered[3] += 1
                    #expect(shadow.kind == .discovery && !shadow.answered)
                    shadow.answered = true
                    shadow.ended = true
                }
                operations[report.operation.raw] = shadow
            }
        }

        for _ in 0..<10_000 {
            let key = peers[Int(random.next() % UInt64(peers.count))]
            switch random.next() % 14 {
            case 0, 1:
                let number = nextOperation
                nextOperation += 1
                operations[number] = Shadow(kind: .connect, peer: key)
                let state = RadioPeripheralState.allCases[Int(random.next() % 4)]
                perform(rig.attribution.connect(key, op(number), state: state))
            case 2:
                if let number = operations.filter({ $0.value.kind == .connect }).keys.sorted().randomElement(using: &random),
                    let owner = operations[number]?.peer
                {
                    operations[number]?.ended = true
                    perform(rig.attribution.cancelConnect(owner, op(number)))
                }
            case 3:
                if let number = operations.filter({ $0.value.kind == .connect }).keys.sorted().randomElement(using: &random),
                    let owner = operations[number]?.peer
                {
                    operations[number]?.ended = true
                    perform(rig.attribution.disconnect(owner, op(number)))
                }
            case 4, 5:
                let number = nextOperation
                nextOperation += 1
                operations[number] = Shadow(kind: .discovery, peer: key)
                perform(rig.attribution.discover(key, op(number)))
            case 6, 7:
                connectOutstanding.remove(key)
                perform(rig.attribution.didConnect(key))
            case 8:
                connectOutstanding.remove(key)
                perform(rig.attribution.didFailToConnect(key, .connectionFailed))
            case 9, 10:
                let state = RadioPeripheralState.allCases[Int(random.next() % 4)]
                perform(rig.attribution.didDisconnect(key, random.next() % 2 == 0 ? nil : .connectionTimeout, state: state))
            case 11:
                chainRunning.remove(key)
                perform(rig.attribution.chainEnded(key, random.next() % 2 == 0 ? .success(tree()) : .failure(.other)))
            case 12:
                rig.advance(Double(random.next() % 3000) / 1000)
                perform(rig.attribution.tick())
            default:
                if random.next() % 6 == 0 {
                    // Everything ends with the power: no operation is named afterwards.
                    for number in operations.keys { operations[number]?.ended = true }
                    connectOutstanding.removeAll()
                    chainRunning.removeAll()
                    perform(rig.attribution.powerLeftOn())
                    rig.attribution.powerOn()
                } else {
                    perform(rig.attribution.tick())
                }
            }
        }
        // The walk reaches every kind of report.
        for count in delivered { #expect(count > 20) }
    }
}
