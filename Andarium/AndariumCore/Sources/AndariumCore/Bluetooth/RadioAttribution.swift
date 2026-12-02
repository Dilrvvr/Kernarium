// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What Core Bluetooth says of a peripheral's state (`CBPeripheralState`).
public enum RadioPeripheralState: String, CaseIterable, Sendable {
    case disconnected, connecting, connected, disconnecting
}

/// The class of a radio error, for the counters (never its value).
public enum RadioErrorClass: String, CaseIterable, Sendable {
    case att, connectionTimeout, peripheralDisconnected, connectionFailed, other

    public init(_ error: RadioError) {
        switch error {
        case .att: self = .att
        case .connectionTimeout: self = .connectionTimeout
        case .peripheralDisconnected: self = .peripheralDisconnected
        case .connectionFailed: self = .connectionFailed
        case .other: self = .other
        }
    }
}

/// What the attribution counted: numbers only, for the bug report (the facts the design leaves open about Core
/// Bluetooth: what a cancelled connect delivers and how soon, what the state says at a disconnection, what survives a
/// power-off, how adoption turns out).
public struct RadioAttributionCounters: Equatable, Sendable {
    public var connectsIssued = 0
    public var cancelsIssued = 0
    /// Connects held for the spacing of 1 s per peripheral or 8 a second, and those held behind an end in progress.
    public var connectsHeldBySpacing = 0
    public var connectsHeldBehindEnd = 0
    /// Holds released by the 2 s timer, not by a callback.
    public var holdsReleasedByTimer = 0
    /// Connects asked of a peripheral that earlier operations left: connected, pending, being ended, or none.
    public var adoptedConnected = 0
    public var adoptedConnecting = 0
    public var adoptedBeingEnded = 0
    public var adoptedNew = 0
    /// A connection nobody asked for (ended by the radio), and callbacks no live operation owned (dropped).
    public var ownerlessConnectionsEnded = 0
    public var ownerlessCallbacks = 0
    /// `didDisconnect` by the peripheral's state at that moment, and those ignored as stale.
    public var disconnectsByState: [RadioPeripheralState: Int] = [:]
    public var disconnectsIgnoredAsStale = 0
    public var chainsStarted = 0
    public var chainsHeld = 0
    public var chainsAbandoned = 0
    /// Cancels of a peripheral that was connecting, and what came first for it within `radioEndWait`.
    public var cancelsOfConnecting = 0
    public var afterCancelConnected = 0
    public var afterCancelFailed = 0
    public var afterCancelDisconnected = 0
    public var afterCancelNothing = 0
    /// The longest time from a cancel to the first callback for the peripheral, in milliseconds.
    public var longestAfterCancelMilliseconds = 0
    public var failuresAfterCancel: [RadioErrorClass: Int] = [:]
    /// What the power left behind: connections and pending connects held at each leave, and what Core Bluetooth said
    /// about them afterwards.
    public var powerLeaves = 0
    public var connectionsAtPowerLeave = 0
    public var pendingConnectsAtPowerLeave = 0
    public var disconnectsWhileOff = 0
    public var failedConnectsWhileOff = 0

    public init() {}
}

/// What each peripheral's connect, connection and discovery chain are, as Core Bluetooth cannot say: its delegate
/// callbacks carry only the peripheral and an error, a connect never times out, a cancel does not wait, and after a
/// disconnection the peripheral's delegate hears nothing more. So the radio decides which operation a callback
/// answers. This type is that decision, with no Core Bluetooth in it (obligations O1 to O7 of `BluetoothRadio`):
///
/// - it is driven by the bridge's calls, the radio's power, Core Bluetooth's callbacks (mapped) and `tick` at
///   `nextDeadline`;
/// - it answers with the calls the radio makes at Core Bluetooth, in order (`Action`);
/// - what it says to the bridge waits in its outgoing queue (`takeNext`), which the radio drains from a posted block,
///   never from inside a call of the bridge or a callback of Core Bluetooth, and one item at a time, so that what
///   an item causes (the bridge ends an operation) still withdraws the items that follow. A report that has not been
///   taken when its operation ends without it (the bridge cancels the operation, the power leaves) is withdrawn:
///   nothing more is said under an operation once it has ended. The radio's other events wait in the same queue
///   (`post`), in order, and an event of a link goes with the link.
///
/// An operation is live from the call that gave it until its end. A connect gets one outcome and, after a success, one
/// disconnection; a discovery one answer. The state is kept only for peripherals with a live operation, a hold, a
/// connection or one being ended, and for the last second of spacing.
public struct RadioAttribution {
    /// A call the radio makes at Core Bluetooth.
    public enum Action: Equatable, Sendable {
        case connectPeripheral(PeerKey)
        case cancelPeripheralConnection(PeerKey)
        case startChain(PeerKey)
        case abandonChain(PeerKey)
    }

    /// What the radio says to the bridge.
    public enum Report: Equatable, Sendable {
        case connected(PeerKey, RadioOperation)
        case connectFailed(PeerKey, RadioOperation, RadioError)
        case disconnected(PeerKey, RadioOperation, RadioError?)
        case discovered(PeerKey, RadioOperation, Result<AttributeTree, RadioError>)

        var operation: RadioOperation {
            switch self {
            case .connected(_, let operation), .connectFailed(_, let operation, _), .disconnected(_, let operation, _),
                .discovered(_, let operation, _):
                operation
            }
        }

        var isDiscovery: Bool {
            if case .discovered = self { return true }
            return false
        }

        var peer: PeerKey {
            switch self {
            case .connected(let peer, _), .connectFailed(let peer, _, _), .disconnected(let peer, _, _), .discovered(let peer, _, _):
                peer
            }
        }
    }

    private enum Phase: Equatable {
        case idle
        /// A `connectPeripheral` is outstanding (or adopted) for `owner`.
        case connecting
        /// The connection stands; `owner` made it.
        case connected
        /// A `cancelPeripheralConnection` has been made (or Core Bluetooth is disconnecting it): the end has not come.
        case ending(since: UInt64)
    }

    private struct Peripheral {
        var phase = Phase.idle
        var owner: RadioOperation?
        /// The connect asked while the peripheral could not take it, and since when.
        var held: RadioOperation?
        var heldSince: UInt64 = 0
        var chain: (operation: RadioOperation, deadline: UInt64)?
        var heldDiscovery: RadioOperation?
        /// When a connecting peripheral was cancelled, and whether anything has come of it.
        var cancelledAt: UInt64?

        var isEmpty: Bool {
            phase == .idle && owner == nil && held == nil && chain == nil && heldDiscovery == nil && cancelledAt == nil
        }
    }

    public private(set) var counters = RadioAttributionCounters()
    private let clock: () -> UInt64
    private var on = false
    private var peripherals: [PeerKey: Peripheral] = [:]
    /// When each peripheral last had a `connectPeripheral` or a `cancelPeripheralConnection`, for the last second.
    private var lastCall: [PeerKey: UInt64] = [:]
    /// When `connectPeripheral` was last made, in all peripherals, for the last second.
    private var connectTimes: [UInt64] = []
    private var outgoing: [RadioOutgoing] = []

    public init(clock: @escaping () -> UInt64) {
        self.clock = clock
    }

    /// What the type holds, for the test that shows it returns to empty.
    public var stateCount: Int { peripherals.count + lastCall.count + connectTimes.count + outgoing.count }

    /// Whether the attribution holds something for the peripheral (a live operation, a hold, a connection, one being
    /// ended): the radio keeps its peripheral object while it does.
    public func isBusy(_ peer: PeerKey) -> Bool { peripherals[peer] != nil }

    // MARK: What the radio says to the bridge

    /// Whether anything waits to be said, a report or an event.
    public var hasReports: Bool { !outgoing.isEmpty }

    /// The next thing to say, in order, or nil. The radio takes one, says it, and takes the next only then.
    public mutating func takeNext() -> RadioOutgoing? {
        outgoing.isEmpty ? nil : outgoing.removeFirst()
    }

    /// Every report that waits, in order (the events stay). For the tests of the decisions; the radio uses `takeNext`.
    public mutating func takeReports() -> [Report] {
        var taken: [Report] = []
        outgoing.removeAll { item in
            guard case .report(let report) = item else { return false }
            taken.append(report)
            return true
        }
        return taken
    }

    /// An event of the radio's own (not a decision of this type) that waits in order with the reports. The power and
    /// an advertisement are not a link's; the rest are, and are withdrawn with the link.
    public mutating func post(_ event: RadioEvent) {
        // An event of a link is about nothing once the link is over: the power has left `on`, or the disconnection that
        // ends it waits to be said (the bridge ends the link with that item, and one behind it would count as stale).
        if let peer = event.linkPeer, !on || disconnectionWaits(peer) { return }
        outgoing.append(.event(event))
    }

    /// Whether the peripheral's connection stands for its owner: the one thing a stale callback must not end.
    public func isConnected(_ peer: PeerKey) -> Bool { peripherals[peer]?.phase == .connected }

    /// A connect the radio cannot make (it holds no peripheral for the peer): answered failed, from the queue, and
    /// withdrawn like any report when the bridge cancels it or the power leaves `on`. Nothing is said while off.
    public mutating func refuseConnect(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError) {
        guard on else { return }
        say(.connectFailed(peer, operation, error))
    }

    // MARK: The bridge's calls

    /// A connect under a new operation. `state` is what Core Bluetooth says of the peripheral now.
    public mutating func connect(_ peer: PeerKey, _ operation: RadioOperation, state: RadioPeripheralState) -> [Action] {
        guard on else { return [] }
        let now = clock()
        prune(now)
        var peripheral = peripherals[peer] ?? Peripheral()
        switch peripheral.phase {
        case .connecting, .connected:
            // The bridge asked again without ending the earlier one: that one is over, silently, and this one takes
            // what stands.
            retract(peripheral.owner)
            peripheral.owner = operation
            if peripheral.phase == .connected { say(.connected(peer, operation)) }
        case .ending:
            hold(&peripheral, operation, now)
            counters.connectsHeldBehindEnd += 1
        case .idle:
            retract(peripheral.held)
            peripheral.held = nil
            switch state {
            case .connected:
                counters.adoptedConnected += 1
                peripheral.phase = .connected
                peripheral.owner = operation
                say(.connected(peer, operation))
            case .connecting:
                counters.adoptedConnecting += 1
                peripheral.phase = .connecting
                peripheral.owner = operation
            case .disconnecting:
                counters.adoptedBeingEnded += 1
                counters.connectsHeldBehindEnd += 1
                peripheral.phase = .ending(since: now)
                hold(&peripheral, operation, now)
            case .disconnected:
                counters.adoptedNew += 1
                hold(&peripheral, operation, now)
            }
        }
        var actions: [Action] = []
        release(peer, &peripheral, now, &actions)
        store(peer, peripheral)
        return actions
    }

    /// Ends the connect `operation`: now, and silently. What it owns at Core Bluetooth is ended there.
    public mutating func cancelConnect(_ peer: PeerKey, _ operation: RadioOperation) -> [Action] {
        end(peer, operation)
    }

    /// Ends the link of the connect `operation`, as `cancelConnect` does.
    public mutating func disconnect(_ peer: PeerKey, _ operation: RadioOperation) -> [Action] {
        end(peer, operation)
    }

    private mutating func end(_ peer: PeerKey, _ operation: RadioOperation) -> [Action] {
        retract(operation)
        guard on, var peripheral = peripherals[peer] else { return [] }
        let now = clock()
        var actions: [Action] = []
        if peripheral.held == operation {
            peripheral.held = nil
        } else if peripheral.owner == operation {
            peripheral.owner = nil
            if peripheral.phase == .connecting {
                counters.cancelsOfConnecting += 1
                peripheral.cancelledAt = now
            }
            peripheral.phase = .ending(since: now)
            lastCall[peer] = now
            counters.cancelsIssued += 1
            actions.append(.cancelPeripheralConnection(peer))
            // The link's discovery is over with it, and the bridge has forgotten it.
            if peripheral.chain != nil {
                peripheral.chain = nil
                actions.append(.abandonChain(peer))
            }
            peripheral.heldDiscovery = nil
            withdrawLinkItems(peer)
        }
        store(peer, peripheral)
        return actions
    }

    /// A discovery under a new operation: the chain starts now, or when the one that runs has ended.
    public mutating func discover(_ peer: PeerKey, _ operation: RadioOperation) -> [Action] {
        guard on else { return [] }
        let now = clock()
        guard var peripheral = peripherals[peer], peripheral.phase == .connected else {
            // A disconnection that waits to be said ends the link and, with it, this discovery: nothing is said under
            // it after that report.
            if !disconnectionWaits(peer) { say(.discovered(peer, operation, .failure(.peripheralDisconnected))) }
            return []
        }
        var actions: [Action] = []
        if peripheral.chain == nil {
            peripheral.chain = (operation, now &+ BluetoothLimits.radioChainTimeout)
            counters.chainsStarted += 1
            actions.append(.startChain(peer))
        } else {
            // The bridge asks for one discovery at a time: an earlier one that waits is forgotten by it.
            retract(peripheral.heldDiscovery)
            peripheral.heldDiscovery = operation
            counters.chainsHeld += 1
        }
        store(peer, peripheral)
        return actions
    }

    // MARK: Power

    /// The power left `on`: every operation ends, silently, and what Core Bluetooth still has is for a later connect
    /// to take (or for the callbacks that come to find no owner).
    public mutating func powerLeftOn() -> [Action] {
        guard on else { return [] }
        on = false
        counters.powerLeaves += 1
        var actions: [Action] = []
        for peer in sortedPeers() {
            guard let peripheral = peripherals[peer] else { continue }
            switch peripheral.phase {
            case .connected: counters.connectionsAtPowerLeave += 1
            case .connecting: counters.pendingConnectsAtPowerLeave += 1
            case .idle, .ending: break
            }
            if peripheral.chain != nil { actions.append(.abandonChain(peer)) }
        }
        peripherals.removeAll()
        // Every operation is over and so is every link: what waited under them is withdrawn, and what is no link's (the
        // power, an advertisement) is still to be said.
        outgoing.removeAll { item in
            switch item {
            case .report: true
            case .event(let event): event.linkPeer != nil
            }
        }
        return actions
    }

    public mutating func powerOn() {
        on = true
    }

    // MARK: Core Bluetooth's callbacks

    public mutating func didConnect(_ peer: PeerKey) -> [Action] {
        guard on else { return [] }
        let now = clock()
        var peripheral = peripherals[peer] ?? Peripheral()
        var actions: [Action] = []
        switch peripheral.phase {
        case .connecting:
            if let owner = peripheral.owner { say(.connected(peer, owner)) }
            peripheral.phase = .connected
        case .ending:
            noteFirstCallback(&peripheral, now) { $0.afterCancelConnected += 1 }
            if let held = peripheral.held {
                // One Core Bluetooth connection serves whoever wants the peripheral.
                peripheral.held = nil
                peripheral.owner = held
                peripheral.phase = .connected
                say(.connected(peer, held))
            } else {
                // A connection nobody wants now (the connect was cancelled while it was connecting, and nothing took
                // its place): ended on the object the callback names, like a connection nobody asked for.
                counters.ownerlessConnectionsEnded += 1
                peripheral.phase = .ending(since: now)
                lastCall[peer] = now
                counters.cancelsIssued += 1
                actions.append(.cancelPeripheralConnection(peer))
            }
        case .idle:
            if let held = peripheral.held {
                // A connect held for spacing is completed by the connection that stands.
                peripheral.held = nil
                peripheral.owner = held
                peripheral.phase = .connected
                say(.connected(peer, held))
            } else {
                // A connection nobody asked for.
                counters.ownerlessConnectionsEnded += 1
                peripheral.phase = .ending(since: now)
                lastCall[peer] = now
                counters.cancelsIssued += 1
                actions.append(.cancelPeripheralConnection(peer))
            }
        case .connected:
            break
        }
        release(peer, &peripheral, now, &actions)
        store(peer, peripheral)
        return actions
    }

    public mutating func didFailToConnect(_ peer: PeerKey, _ error: RadioError) -> [Action] {
        guard on else {
            counters.failedConnectsWhileOff += 1
            return []
        }
        let now = clock()
        var peripheral = peripherals[peer] ?? Peripheral()
        var actions: [Action] = []
        switch peripheral.phase {
        case .connecting:
            if let owner = peripheral.owner { say(.connectFailed(peer, owner, error)) }
            peripheral.owner = nil
            peripheral.phase = .idle
        case .ending:
            noteFirstCallback(&peripheral, now) {
                $0.afterCancelFailed += 1
                $0.failuresAfterCancel[RadioErrorClass(error), default: 0] += 1
            }
            peripheral.phase = .idle
        case .idle, .connected:
            counters.ownerlessCallbacks += 1
        }
        release(peer, &peripheral, now, &actions)
        store(peer, peripheral)
        return actions
    }

    /// `state` is the peripheral's state at the moment of the callback: a disconnection while it says connected is the
    /// end of an earlier connection, not of the current one.
    public mutating func didDisconnect(_ peer: PeerKey, _ error: RadioError?, state: RadioPeripheralState) -> [Action] {
        counters.disconnectsByState[state, default: 0] += 1
        guard on else {
            counters.disconnectsWhileOff += 1
            return []
        }
        guard state != .connected else {
            counters.disconnectsIgnoredAsStale += 1
            return []
        }
        let now = clock()
        var peripheral = peripherals[peer] ?? Peripheral()
        var actions: [Action] = []
        switch peripheral.phase {
        case .connected:
            // A disconnection ends the chain and what waited for it. They are answered failed first, while the bridge
            // still has them: the disconnection ends the link, and nothing is said under an operation that ended with it.
            if let chain = peripheral.chain {
                peripheral.chain = nil
                actions.append(.abandonChain(peer))
                say(.discovered(peer, chain.operation, .failure(error ?? .peripheralDisconnected)))
            }
            if let waiting = peripheral.heldDiscovery {
                peripheral.heldDiscovery = nil
                say(.discovered(peer, waiting, .failure(.peripheralDisconnected)))
            }
            if let owner = peripheral.owner {
                if withdrawConnected(peer, owner) {
                    // The success was never told (it waits behind other items, or the pass that carries it has not
                    // run), and the bridge would publish a handle for a link that has ended before the next pass
                    // says so: the create fails instead, and nothing says it connected.
                    say(.connectFailed(peer, owner, error ?? .connectionFailed))
                } else {
                    say(.disconnected(peer, owner, error))
                }
            }
            peripheral.owner = nil
            peripheral.phase = .idle
        case .ending:
            noteFirstCallback(&peripheral, now) { $0.afterCancelDisconnected += 1 }
            peripheral.phase = .idle
        case .connecting, .idle:
            counters.ownerlessCallbacks += 1
        }
        release(peer, &peripheral, now, &actions)
        store(peer, peripheral)
        return actions
    }

    /// The chain of the peripheral ended with its result (the radio's own chain says when).
    public mutating func chainEnded(_ peer: PeerKey, _ result: Result<AttributeTree, RadioError>) -> [Action] {
        guard on, var peripheral = peripherals[peer], let chain = peripheral.chain else { return [] }
        peripheral.chain = nil
        say(.discovered(peer, chain.operation, result))
        var actions: [Action] = []
        startWaitingDiscovery(peer, &peripheral, clock(), &actions)
        store(peer, peripheral)
        return actions
    }

    // MARK: Time

    /// The time `tick` next has work, or nil.
    public var nextDeadline: UInt64? {
        var due: [UInt64] = []
        for (peer, peripheral) in peripherals {
            if let chain = peripheral.chain { due.append(chain.deadline) }
            switch peripheral.phase {
            case .ending(let since): due.append(since &+ BluetoothLimits.radioEndWait)
            case .idle: if peripheral.held != nil { due.append(releaseTime(peer)) }
            case .connecting, .connected: break
            }
        }
        return due.min()
    }

    /// Does what is due: abandons a chain after 20 s, takes an end that Core Bluetooth never reported as done after
    /// 2 s, and makes the connects that were held for spacing.
    public mutating func tick() -> [Action] {
        guard on else { return [] }
        let now = clock()
        prune(now)
        var actions: [Action] = []
        let order = peripherals.keys.sorted { first, second in
            let (left, right) = (peripherals[first]?.heldSince ?? 0, peripherals[second]?.heldSince ?? 0)
            return left != right ? left < right : first.bytes.lexicographicallyPrecedes(second.bytes)
        }
        for peer in order {
            guard var peripheral = peripherals[peer] else { continue }
            if let chain = peripheral.chain, now >= chain.deadline {
                counters.chainsAbandoned += 1
                peripheral.chain = nil
                actions.append(.abandonChain(peer))
                say(.discovered(peer, chain.operation, .failure(.other)))
                startWaitingDiscovery(peer, &peripheral, now, &actions)
            }
            if case .ending(let since) = peripheral.phase, now >= since &+ BluetoothLimits.radioEndWait {
                if peripheral.cancelledAt != nil {
                    counters.afterCancelNothing += 1
                    peripheral.cancelledAt = nil
                }
                if peripheral.held != nil { counters.holdsReleasedByTimer += 1 }
                peripheral.phase = .idle
            }
            release(peer, &peripheral, now, &actions)
            store(peer, peripheral)
        }
        return actions
    }

    // MARK: Holds and spacing

    private func sortedPeers() -> [PeerKey] {
        peripherals.keys.sorted { $0.bytes.lexicographicallyPrecedes($1.bytes) }
    }

    private mutating func hold(_ peripheral: inout Peripheral, _ operation: RadioOperation, _ now: UInt64) {
        // The bridge asks for one connect at a time: an earlier one that waits is forgotten by it.
        retract(peripheral.held)
        peripheral.held = operation
        peripheral.heldSince = now
    }

    /// When a connect for the peripheral may next be made: 1 s after its last call, and within 8 a second in all.
    private func releaseTime(_ peer: PeerKey) -> UInt64 {
        var due: UInt64 = 0
        if let last = lastCall[peer] { due = last &+ BluetoothLimits.radioConnectSpacing }
        if connectTimes.count >= BluetoothLimits.radioConnectsPerSecond {
            due = max(due, connectTimes[connectTimes.count - BluetoothLimits.radioConnectsPerSecond] &+ BluetoothLimits.radioConnectSpacing)
        }
        return due
    }

    /// Makes the held connect if the peripheral is not busy and the spacing allows.
    private mutating func release(_ peer: PeerKey, _ peripheral: inout Peripheral, _ now: UInt64, _ actions: inout [Action]) {
        guard let held = peripheral.held, peripheral.phase == .idle else { return }
        guard now >= releaseTime(peer) else {
            if peripheral.heldSince == now { counters.connectsHeldBySpacing += 1 }
            return
        }
        peripheral.held = nil
        peripheral.owner = held
        peripheral.phase = .connecting
        lastCall[peer] = now
        connectTimes.append(now)
        counters.connectsIssued += 1
        actions.append(.connectPeripheral(peer))
    }

    private mutating func startWaitingDiscovery(
        _ peer: PeerKey, _ peripheral: inout Peripheral, _ now: UInt64, _ actions: inout [Action]
    ) {
        guard let waiting = peripheral.heldDiscovery else { return }
        peripheral.heldDiscovery = nil
        if peripheral.phase == .connected {
            peripheral.chain = (waiting, now &+ BluetoothLimits.radioChainTimeout)
            counters.chainsStarted += 1
            actions.append(.startChain(peer))
        } else {
            say(.discovered(peer, waiting, .failure(.peripheralDisconnected)))
        }
    }

    /// The first thing Core Bluetooth said for a cancelled, connecting peripheral.
    private mutating func noteFirstCallback(_ peripheral: inout Peripheral, _ now: UInt64, _ count: (inout RadioAttributionCounters) -> Void) {
        guard let cancelled = peripheral.cancelledAt else { return }
        peripheral.cancelledAt = nil
        count(&counters)
        counters.longestAfterCancelMilliseconds = max(
            counters.longestAfterCancelMilliseconds, Int(clamping: (now &- cancelled) / BluetoothLimits.nanosecondsPerMillisecond))
    }

    private mutating func prune(_ now: UInt64) {
        lastCall = lastCall.filter { now < $0.value || now - $0.value < BluetoothLimits.radioConnectSpacing }
        connectTimes.removeAll { now >= $0 && now - $0 >= BluetoothLimits.radioConnectSpacing }
    }

    private mutating func store(_ peer: PeerKey, _ peripheral: Peripheral) {
        peripherals[peer] = peripheral.isEmpty ? nil : peripheral
    }

    /// Whether a disconnection of the peer's link waits to be said.
    private func disconnectionWaits(_ peer: PeerKey) -> Bool {
        outgoing.contains { item in
            if case .report(.disconnected(let waiting, _, _)) = item { return waiting == peer }
            return false
        }
    }

    private mutating func say(_ report: Report) {
        outgoing.append(.report(report))
    }

    /// Withdraws what waits to be said under an operation that has ended.
    private mutating func retract(_ operation: RadioOperation?) {
        guard let operation, !outgoing.isEmpty else { return }
        outgoing.removeAll { item in
            guard case .report(let report) = item else { return false }
            return report.operation == operation
        }
    }

    /// Withdraws the success of a connect that waits to be said; whether there was one.
    private mutating func withdrawConnected(_ peer: PeerKey, _ operation: RadioOperation) -> Bool {
        guard let index = outgoing.firstIndex(where: { item in
            if case .report(.connected(let waiting, let waitingOperation)) = item { return waiting == peer && waitingOperation == operation }
            return false
        }) else { return false }
        outgoing.remove(at: index)
        return true
    }

    /// Withdraws what waits to be said of a peer's link: its discovery reports and the events of its attributes.
    private mutating func withdrawLinkItems(_ peer: PeerKey) {
        outgoing.removeAll { item in
            switch item {
            case .report(let report): report.peer == peer && report.isDiscovery
            case .event(let event): event.linkPeer == peer
            }
        }
    }
}
