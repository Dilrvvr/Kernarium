// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// Where the application is, and what the radio may do about it: the policy as a pure state machine, and the gate
/// between the bridge and a scripted radio.
struct BluetoothSessionPolicyTests {
    private let second = BluetoothLimits.nanosecondsPerSecond

    private func connect(_ rig: BridgeRig, _ box: ScriptedPeripheral) {
        rig.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key))))
    }

    private func calls(_ rig: BridgeRig, _ key: PeerKey) -> [ScriptedRadio.Call] {
        rig.radio.calls.filter {
            switch $0 {
            case .connect(let peer), .cancelConnect(let peer), .disconnect(let peer): return peer == key
            default: return false
            }
        }
    }

    private func scanStarts(_ rig: BridgeRig) -> Int {
        rig.radio.calls.filter { if case .scanning(true, _) = $0 { true } else { false } }.count
    }

    /// A box that is linked, and a box whose create connection the radio never answers.
    private func linkAndPending(_ rig: BridgeRig) -> (link: BridgeRig.Link, pending: ScriptedPeripheral) {
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(1)))
        let pending = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(2)))
        rig.radio.silent.insert(pending.key)
        connect(rig, pending)
        rig.settle()
        return (link, pending)
    }

    // MARK: The policy

    @Test func theLimitIsMeasuredFromLeavingTheFront() {
        var policy = BluetoothSessionPolicy()
        let start = 50 * second
        #expect(policy.setFront(true, now: start) == nil)
        #expect(policy.deadline == nil)
        #expect(policy.setFront(false, now: start) == .leftFront)
        #expect(policy.deadline == start + 180 * second)
        #expect(!policy.linksDue(now: start + 180 * second - 1))
        #expect(policy.linksDue(now: start + 180 * second))
        policy.linksWereEnded()
        #expect(!policy.linksDue(now: start + 1000 * second))
        #expect(policy.deadline == nil)
        #expect(policy.setFront(true, now: start + 400 * second) == .returned(awayFor: 400 * second, limitReached: true))
        #expect(policy.longestAway == 400 * second)
        // A short stretch away reaches no limit, and leaves the longest as it was.
        _ = policy.setFront(false, now: start + 500 * second)
        #expect(policy.setFront(true, now: start + 510 * second) == .returned(awayFor: 10 * second, limitReached: false))
        #expect(policy.longestAway == 400 * second)
        #expect(!policy.linksDue(now: start + 900 * second))
    }

    // MARK: Away under and at the limit

    @Test func awayUnderTheLimitKeepsLinksAndAtTheLimitEndsThemWithReason08AndTheCreatesStayPending() throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        let (link, pending) = linkAndPending(rig)
        rig.scan(true)
        _ = rig.takeEvents()
        gate.update(front: false)
        rig.advance(milliseconds: 179_000)
        #expect(rig.bridge.linkCount == 1)
        #expect(BridgeRig.disconnections(rig.takeEvents()).isEmpty)
        #expect(!gate.ended)
        // The guest still has its scan enabled and hears nothing; the pending connect stays.
        #expect(calls(rig, pending.key) == [.connect(pending.key)])
        rig.advance(milliseconds: 1_000)
        #expect(gate.ended)
        let events = rig.takeEvents()
        #expect(BridgeRig.disconnections(events).map(\.0) == [link.handle])
        #expect(BridgeRig.disconnections(events).map(\.1) == [0x08])
        #expect(rig.bridge.linkCount == 0)
        // The gate ended what the radio held, by operation, and the bridge saw only the power leave.
        #expect(calls(rig, link.key).last == .disconnect(link.key))
        #expect(calls(rig, pending.key).last == .cancelConnect(pending.key))
        #expect(gate.reportedPower == .off)
        #expect(gate.counters.linksEndedByAwayRule == 1)
        #expect(gate.counters.connectsEndedByAwayRule == 1)
        // The create is still pending for the guest: no failure was told.
        #expect(events.compactMap(BridgeRig.connectionHandle).isEmpty)
        #expect(rig.controller.state.pending != nil)
        rig.advance(milliseconds: 5_000)
        #expect(rig.bridge.counters.radioStale == 0)
    }

    @Test func returningReportsTheRadioOnAndEachConnectAndTheScanAreIssuedOnce() throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        let (link, pending) = linkAndPending(rig)
        rig.scan(true)
        gate.update(front: false)
        rig.advance(milliseconds: 181_000)
        _ = rig.takeEvents()
        let startsBefore = scanStarts(rig)
        #expect(calls(rig, pending.key).filter { $0 == .connect(pending.key) }.count == 1)
        gate.update(front: true)
        rig.settle()
        #expect(gate.reportedPower == .on)
        #expect(scanStarts(rig) == startsBefore + 1)
        #expect(calls(rig, pending.key).filter { $0 == .connect(pending.key) }.count == 2)
        // The linked peer was not asked for by the guest again: it is a link of the guest's that ended.
        #expect(calls(rig, link.key).filter { $0 == .connect(link.key) }.count == 1)
        #expect(rig.radio.scanning)
        rig.advance(milliseconds: 5_000)
        #expect(calls(rig, pending.key).filter { $0 == .connect(pending.key) }.count == 2)
        #expect(rig.bridge.counters.radioStale == 0)
    }

    @Test func anEdgeCarriesTheTimeItHappenedAtAndNotTheTimeItWasHeard() throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        let (link, _) = linkAndPending(rig)
        rig.scan(true)
        _ = rig.takeEvents()
        // The application left, and was suspended before the edge was heard: ten minutes later both edges are.
        let left = rig.now
        rig.now += 600 * second
        gate.update(front: false, at: left)
        gate.update(front: true, at: rig.now)
        rig.settle()
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.0) == [link.handle])
        #expect(gate.counters.longestAwayMilliseconds == 600_000)
        // An edge heard out of order (an earlier reading after a later one) is no time away at all.
        gate.update(front: false, at: rig.now)
        gate.update(front: true, at: rig.now - second)
        #expect(gate.counters.longestAwayMilliseconds == 600_000)
    }

    @Test func aSuspendedApplicationThatReturnsAfterTenMinutesEndsTheLinksBeforeTheScanResumes() throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        let (link, _) = linkAndPending(rig)
        rig.scan(true)
        _ = rig.takeEvents()
        gate.update(front: false)
        // No timer ran: the process was suspended.
        rig.now += 600 * second
        rig.radio.clearCalls()
        gate.update(front: true)
        rig.settle()
        let all = rig.radio.calls
        let ended = try #require(all.firstIndex(of: .disconnect(link.key)))
        let scan = try #require(all.firstIndex { if case .scanning(true, _) = $0 { true } else { false } })
        #expect(ended < scan)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
        #expect(rig.bridge.linkCount == 0)
        #expect(gate.counters.longestAwayMilliseconds == 600_000)
        #expect(gate.reportedPower == .on)
    }

    @Test func awayUnderTheLimitStopsTheScanAndReturningStartsItAgainWithLinksKept() throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        let link = rig.link(ScriptedPeripheral.box(key: BridgeRig.key(1)))
        let other = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(3)))
        rig.scan(true)
        #expect(rig.radio.scanning)
        gate.update(front: false)
        #expect(!rig.radio.scanning)
        rig.advance(milliseconds: 100_000)
        rig.radio.advertise(link.key)
        #expect(gate.counters.advertisementsDroppedAway == 1)
        // The bridge's calls pass through while away under the limit: the guest connects another peer.
        rig.radio.silent.insert(other.key)
        connect(rig, other)
        rig.settle()
        #expect(calls(rig, other.key) == [.connect(other.key)])
        gate.update(front: true)
        rig.settle()
        #expect(rig.radio.scanning)
        #expect(rig.bridge.linkCount == 1)
        #expect(calls(rig, link.key).filter { $0 == .disconnect(link.key) }.isEmpty)
        // Not again: a stretch away under the limit made no start but its return's.
        #expect(gate.counters.scanStartsMade == 2)
    }

    @Test func advertisementsWhileAwayAreDroppedAndCountedAndReachTheGuestWhenBackInFront() throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        let beacon = ScriptedPeripheral.beacon(key: BridgeRig.key(7))
        rig.radio.add(beacon)
        rig.scan(true)
        _ = rig.takeEvents()
        rig.radio.advertise(beacon.key)
        rig.settle()
        #expect(rig.takeEvents().contains { $0.subevent == 0x02 })
        gate.update(front: false)
        rig.radio.advertise(beacon.key)
        rig.radio.advertise(beacon.key)
        rig.settle()
        #expect(rig.takeEvents().isEmpty)
        #expect(gate.counters.advertisementsDroppedAway == 2)
        gate.update(front: true)
        rig.advance(milliseconds: 1_100)
        _ = rig.takeEvents()
        rig.radio.advertise(beacon.key)
        rig.settle()
        #expect(rig.takeEvents().contains { $0.subevent == 0x02 })
        #expect(gate.counters.advertisementsDroppedAway == 2)
    }

    // MARK: The need for the radio

    private func lazyGatedRig() -> (rig: BridgeRig, gate: BluetoothRadioGate) {
        let rig = BridgeRig(radioPower: .unknown, radioOnNeed: .on, gated: true)
        return (rig, rig.gate!)
    }

    @Test func aScanTheGuestStartsWhileAwayAsksForTheRadioAtTheReturn() {
        let (rig, gate) = lazyGatedRig()
        gate.update(front: false)
        rig.scan(true)
        rig.advance(milliseconds: 5_000)
        // The system's power alert is raised by the manager's creation: not from the background.
        #expect(rig.radio.neededCount == 0)
        #expect(scanStarts(rig) == 0)
        gate.update(front: true)
        rig.settle()
        #expect(rig.radio.neededCount == 1)
        #expect(scanStarts(rig) == 1)
    }

    @Test func aConnectTheGuestMakesWhileAwayAsksForTheRadioAtTheReturnAndIsConnectedOnce() {
        let (rig, gate) = lazyGatedRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(1)))
        gate.update(front: false)
        connect(rig, box)
        rig.advance(milliseconds: 5_000)
        #expect(rig.radio.neededCount == 0)
        #expect(calls(rig, box.key).isEmpty)
        gate.update(front: true)
        rig.settle()
        #expect(rig.radio.neededCount == 1)
        #expect(calls(rig, box.key) == [.connect(box.key)])
    }

    @Test func aNeedThatEndedWhileAwayIsDroppedAndSaidAgainWhenTheGuestWantsTheRadioInFront() {
        let (rig, gate) = lazyGatedRig()
        gate.update(front: false)
        rig.scan(true)
        rig.scan(false)
        gate.update(front: true)
        rig.settle()
        #expect(rig.radio.neededCount == 0)
        #expect(scanStarts(rig) == 0)
        // The guest wants it now, in front: the bridge asks again.
        rig.advance(milliseconds: 1_000)
        rig.scan(true)
        #expect(rig.radio.neededCount == 1)
        #expect(scanStarts(rig) == 1)
    }

    /// The latest state the owner submitted, as the gate's admission sees it: the owner's leave can land at the n-th
    /// admission (the gate asks before every start of radio work and before the calls that follow a return).
    private final class SubmittedFrontStub {
        var front = true
        private(set) var admissions = 0
        var leaveAtAdmission: Int?
        var atLeave: (() -> Void)?

        func whileFront(_ call: () -> Void) -> Bool {
            admissions += 1
            if admissions == leaveAtAdmission {
                front = false
                atLeave?()
            }
            guard front else { return false }
            call()
            return true
        }
    }

    /// One return after a scan was wanted away, with the owner's leave landing at admission `leaveAt` (or at none):
    /// what the radio was asked for by then, and what it was asked for in the end.
    private func returnWithALeave(at leaveAt: Int?) -> (admissions: Int, atLeave: (needs: Int, starts: Int)?, needs: Int, starts: Int) {
        let stub = SubmittedFrontStub()
        let rig = BridgeRig(radioPower: .unknown, radioOnNeed: .on, gated: true, whileFront: { stub.whileFront($0) })
        let gate = rig.gate!
        gate.update(front: false)
        rig.scan(true)
        rig.advance(milliseconds: 5_000)
        stub.leaveAtAdmission = leaveAt.map { stub.admissions + $0 }
        var atLeave: (needs: Int, starts: Int)?
        stub.atLeave = { atLeave = (rig.radio.neededCount, self.scanStarts(rig)) }
        let before = stub.admissions
        gate.update(front: true)
        rig.settle()
        rig.advance(milliseconds: 1_100)
        return (stub.admissions - before, atLeave, rig.radio.neededCount, scanStarts(rig))
    }

    @Test func aLeaveLandingAtAnyAdmissionOfAReturnStartsNothingMoreAndTheReturnThatStandsStartsOnce() throws {
        let admissions = returnWithALeave(at: nil).admissions
        // The return asks before the return itself, before the scan it resumes, and before the need it passes on.
        #expect(admissions >= 3)
        for leaveAt in 1...admissions {
            let stub = SubmittedFrontStub()
            let rig = BridgeRig(radioPower: .unknown, radioOnNeed: .on, gated: true, whileFront: { stub.whileFront($0) })
            let gate = try #require(rig.gate)
            gate.update(front: false)
            rig.scan(true)
            rig.advance(milliseconds: 5_000)
            var atLeave: (needs: Int, starts: Int)?
            stub.leaveAtAdmission = stub.admissions + leaveAt
            stub.atLeave = { atLeave = (rig.radio.neededCount, scanStarts(rig)) }
            gate.update(front: true)
            rig.settle()
            let landed = try #require(atLeave, "the leave landed at admission \(leaveAt)")
            // Nothing is started once the leave was submitted, wherever it landed.
            #expect(rig.radio.neededCount == landed.needs, "at admission \(leaveAt)")
            #expect(scanStarts(rig) == landed.starts, "at admission \(leaveAt)")
            // The leave is served, and a return that stands passes the need on once and starts the scan.
            gate.update(front: false)
            rig.settle()
            rig.advance(milliseconds: 1_100)
            stub.front = true
            stub.leaveAtAdmission = nil
            gate.update(front: true)
            rig.settle()
            #expect(rig.radio.neededCount == 1, "at admission \(leaveAt)")
            #expect(scanStarts(rig) == landed.starts + 1, "at admission \(leaveAt)")
        }
    }

    @Test func aNeedTheBridgeSaysAfterALeaveWasSubmittedWaitsForTheReturnThatStands() {
        let stub = SubmittedFrontStub()
        let rig = BridgeRig(radioPower: .unknown, radioOnNeed: .on, gated: true, whileFront: { stub.whileFront($0) })
        let gate = rig.gate!
        // In front by the gate's own state, away by the owner's latest: the leave is submitted and not yet served.
        stub.front = false
        rig.scan(true)
        rig.advance(milliseconds: 5_000)
        #expect(rig.radio.neededCount == 0)
        #expect(scanStarts(rig) == 0)
        gate.update(front: false)
        rig.settle()
        stub.front = true
        gate.update(front: true)
        rig.settle()
        #expect(rig.radio.neededCount == 1)
        #expect(scanStarts(rig) == 1)
    }

    @Test func aReturnWithNoLeaveAsksForTheRadioOnceAndStartsTheScanOnce() {
        let result = returnWithALeave(at: nil)
        #expect(result.atLeave == nil)
        #expect(result.needs == 1)
        #expect(result.starts == 1)
    }

    // MARK: Scan starts

    @Test func frontAndAwayToggledTwentyTimesInASecondMakeAtMostTwoScanStartsASecond() throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        rig.scan(true)
        var times: [UInt64] = [rig.now]
        var seen = scanStarts(rig)
        func note() {
            let now = scanStarts(rig)
            if now > seen { times += Array(repeating: rig.now, count: now - seen) }
            seen = now
        }
        for _ in 0..<20 {
            gate.update(front: false)
            rig.advance(milliseconds: 25)
            gate.update(front: true)
            rig.advance(milliseconds: 25)
            note()
        }
        // What the limit held is made at the gate's deadline, and the scan runs at the end.
        rig.advance(milliseconds: 1_100)
        note()
        #expect(rig.radio.scanning)
        for time in times { #expect(times.filter { $0 >= time && $0 - time < second }.count <= BluetoothLimits.scanStartsPerSecond) }
        #expect(gate.counters.scanStartsHeld > 0)
    }

    @Test func aStartTheBridgeAsksForWhileTheLimitHoldsIsMadeAtTheGatesDeadlineIfStillWanted() {
        let clock = RigClock()
        let radio = ScriptedRadio(clock: { clock.now })
        let gate = BluetoothRadioGate(radio: radio, clock: { clock.now })
        gate.radioPower(.on)
        gate.setScanning(true, allowDuplicates: true)
        gate.update(front: false)
        gate.update(front: true)
        // Two starts have been made in this second: the next waits.
        gate.update(front: false)
        gate.update(front: true)
        gate.setScanning(true, allowDuplicates: false)
        #expect(radio.calls.filter { if case .scanning(true, _) = $0 { true } else { false } }.count == 2)
        #expect(gate.nextDeadline == clock.now + second)
        clock.now += second
        gate.tick()
        #expect(radio.calls.last == .scanning(true, allowDuplicates: false))
        #expect(gate.nextDeadline == nil)
        // A start that is no longer wanted is not made.
        gate.update(front: false)
        gate.update(front: true)
        gate.update(front: false)
        gate.update(front: true)
        gate.setScanning(false, allowDuplicates: false)
        clock.now += 2 * second
        gate.tick()
        #expect(radio.calls.last == .scanning(false, allowDuplicates: false))
        #expect(!radio.scanning)
    }

    // MARK: Power

    @Test(arguments: [RadioPower.off, .unauthorized])
    func iOSBluetoothLeavingOnMidRunEndsTheLinksAndEachConnectAndTheScanAreIssuedOnceAtOn(power: RadioPower) throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        let (link, pending) = linkAndPending(rig)
        rig.scan(true)
        _ = rig.takeEvents()
        let startsBefore = scanStarts(rig)
        gate.radioPower(power)
        rig.settle()
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
        #expect(gate.iosPower == power)
        #expect(gate.reportedPower == power)
        // Nothing is asked of the radio while it is not on.
        rig.radio.clearCalls()
        rig.advance(milliseconds: 5_000)
        #expect(rig.radio.calls.isEmpty)
        gate.radioPower(.on)
        rig.settle()
        #expect(calls(rig, pending.key) == [.connect(pending.key)])
        #expect(calls(rig, link.key).isEmpty)
        #expect(scanStarts(rig) == 1)
        #expect(startsBefore == 1)
        gate.radioPower(.on)
        rig.settle()
        #expect(calls(rig, pending.key) == [.connect(pending.key)])
    }

    /// What the gate keeps of the bridge's work (the scan wish, a retry, the connects, the links and the discoveries) is
    /// forgotten when the radio leaves `on`: the bridge forgets its own operations then, and asks again at `on`.
    @Test func theScanThatWasWantedBeforeABluetoothPowerLossIsNotStartedByALaterReturn() throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        rig.scan(true)
        #expect(scanStarts(rig) == 1)
        gate.radioPower(.off)
        rig.settle()
        // The guest turns its scan off while the radio is off, and the radio comes back.
        rig.scan(false)
        gate.radioPower(.on)
        rig.settle()
        let before = scanStarts(rig)
        gate.update(front: false)
        rig.advance(milliseconds: 10_000)
        gate.update(front: true)
        rig.settle()
        #expect(scanStarts(rig) == before)
    }

    @Test func fivePowerCyclesWithAPendingCreateLeaveNothingForTheAwayRuleToEnd() throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        let (_, pending) = linkAndPending(rig)
        rig.scan(true)
        for _ in 0..<5 {
            gate.radioPower(.off)
            rig.settle()
            gate.radioPower(.on)
            rig.settle()
            // What the gate holds is the bridge's current work only: the one pending connect.
            #expect(gate.trackedOperations == 1)
        }
        rig.radio.clearCalls()
        gate.update(front: false)
        rig.advance(milliseconds: 181_000)
        #expect(gate.ended)
        #expect(gate.counters.connectsEndedByAwayRule == 1)
        #expect(gate.counters.linksEndedByAwayRule == 0)
        #expect(calls(rig, pending.key) == [.cancelConnect(pending.key)])
        #expect(rig.bridge.counters.radioStale == 0)
    }

    @Test func aRetryAndTheWishesAreForgottenWhenThePowerLeavesOn() {
        let clock = RigClock()
        let radio = ScriptedRadio(clock: { clock.now })
        let gate = BluetoothRadioGate(radio: radio, clock: { clock.now })
        gate.radioPower(.on)
        // Two starts in this second, then one that waits for the second to pass.
        gate.setScanning(true, allowDuplicates: true)
        gate.update(front: false)
        gate.update(front: true)
        gate.update(front: false)
        gate.update(front: true)
        gate.setScanning(true, allowDuplicates: false)
        #expect(gate.nextDeadline != nil)
        gate.radioPower(.off)
        #expect(gate.nextDeadline == nil)
        gate.connect(BridgeRig.key(1), RadioOperation(raw: 1))
        gate.discover(BridgeRig.key(1), RadioOperation(raw: 2))
        #expect(gate.trackedOperations == 2)
        gate.radioPower(.unauthorized)
        #expect(gate.trackedOperations == 0)
        radio.clearCalls()
        clock.now += 5 * second
        gate.radioPower(.on)
        gate.tick()
        gate.update(front: false)
        gate.update(front: true)
        #expect(radio.calls.isEmpty)
    }

    @Test func theGateNeverReportsUnknownOrTheSamePowerTwice() {
        let clock = RigClock()
        let radio = ScriptedRadio(clock: { clock.now })
        let gate = BluetoothRadioGate(radio: radio, clock: { clock.now })
        final class Powers: BluetoothRadioEvents {
            var seen: [RadioPower] = []
            func radioPower(_ power: RadioPower) { seen.append(power) }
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
        let powers = Powers()
        gate.events = powers
        for power in [RadioPower.unknown, .on, .on, .off, .off, .unauthorized, .on] { gate.radioPower(power) }
        #expect(powers.seen == [.on, .off, .unauthorized, .on])
        // Away for the limit: the radio is off for the bridge, whatever iOS says, and not twice.
        gate.update(front: false)
        clock.now += 181 * second
        gate.tick()
        gate.radioPower(.off)
        gate.radioPower(.on)
        #expect(powers.seen == [.on, .off, .unauthorized, .on, .off])
        gate.update(front: true)
        #expect(powers.seen == [.on, .off, .unauthorized, .on, .off, .on])
        #expect(gate.iosPower == .on)
    }

    // MARK: Nothing but stops while ended

    @Test func nothingButStopsReachesTheRadioWhileTheLinksAreEndedByTheAwayRule() {
        let clock = RigClock()
        let radio = ScriptedRadio(clock: { clock.now })
        let gate = BluetoothRadioGate(radio: radio, clock: { clock.now })
        gate.radioPower(.on)
        let peer = BridgeRig.key(1)
        gate.connect(peer, RadioOperation(raw: 1))
        gate.setScanning(true, allowDuplicates: true)
        gate.update(front: false)
        clock.now += 181 * second
        gate.tick()
        #expect(gate.ended)
        radio.clearCalls()
        gate.connect(peer, RadioOperation(raw: 2))
        gate.discover(peer, RadioOperation(raw: 3))
        gate.read(peer, AttributeID(raw: 1))
        gate.write(peer, AttributeID(raw: 1), [1], withResponse: true)
        gate.setNotify(peer, AttributeID(raw: 1), true)
        gate.readRSSI(peer)
        gate.setScanning(true, allowDuplicates: false)
        #expect(radio.calls.isEmpty)
        // Stops reach it.
        gate.setNotify(peer, AttributeID(raw: 1), false)
        gate.cancelConnect(peer, RadioOperation(raw: 2))
        gate.disconnect(peer, RadioOperation(raw: 4))
        gate.setScanning(false, allowDuplicates: false)
        #expect(radio.calls == [.setNotify(peer, AttributeID(raw: 1), false), .cancelConnect(peer), .disconnect(peer)])
    }

    @Test func theAnswersToWhatTheGateEndedAreDroppedAndTheOthersPassThrough() throws {
        let rig = BridgeRig(gated: true)
        let gate = try #require(rig.gate)
        let (link, _) = linkAndPending(rig)
        let operation = try #require(rig.radio.issued.last { $0.kind == .connect && $0.peer == link.key }).operation
        gate.update(front: false)
        rig.advance(milliseconds: 181_000)
        // A radio that answers under what was ended is not heard (the bridge saw no stale event of it).
        rig.radio.deliverDisconnected(link.key, .connectionTimeout, operation: operation)
        rig.settle()
        #expect(rig.bridge.counters.radioStale == 0)
        #expect(gate.counters.eventsDroppedWhileEnded == 0)
        // Under another operation the event reaches the bridge, which counts it.
        gate.update(front: true)
        rig.settle()
        rig.radio.deliverDisconnected(link.key, .connectionTimeout, operation: RadioOperation(raw: 9999))
        rig.settle()
        #expect(rig.bridge.counters.radioStale == 1)
    }
}
