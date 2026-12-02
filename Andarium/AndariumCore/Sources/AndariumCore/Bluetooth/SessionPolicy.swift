// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Where the application is, as far as the radio cares: in front (the same edges Haptics and the game controllers
/// follow: active and not held still), or away. Away for `BluetoothLimits.awayLimit` or more, measured on the
/// monotonic clock (which counts while the device sleeps), ends every link: no background mode is declared, and a
/// suspended application cannot keep one.
public struct BluetoothSessionPolicy: Equatable, Sendable {
    public enum Edge: Equatable, Sendable {
        case leftFront
        /// `awayFor` is how long it was away; `limitReached` whether that reached the limit.
        case returned(awayFor: UInt64, limitReached: Bool)
    }

    public private(set) var inFront: Bool
    public private(set) var awaySince: UInt64?
    /// The links were ended for this stretch away.
    public private(set) var linksEnded = false
    public private(set) var longestAway: UInt64 = 0

    public init(inFront: Bool = true) {
        self.inFront = inFront
    }

    /// `now` is the time of the edge: when the application left or came back, not when the edge was heard.
    public mutating func setFront(_ front: Bool, now: UInt64) -> Edge? {
        guard front != inFront else { return nil }
        inFront = front
        if !front {
            awaySince = now
            linksEnded = false
            return .leftFront
        }
        let away = awaySince.map { now >= $0 ? now - $0 : 0 } ?? 0
        awaySince = nil
        linksEnded = false
        longestAway = max(longestAway, away)
        return .returned(awayFor: away, limitReached: away >= BluetoothLimits.awayLimit)
    }

    /// Away long enough that the links must end, and they have not.
    public func linksDue(now: UInt64) -> Bool {
        guard !inFront, !linksEnded, let since = awaySince else { return false }
        return now &- since >= BluetoothLimits.awayLimit
    }

    public mutating func linksWereEnded() {
        linksEnded = true
    }

    /// When the links are due to end, or nil.
    public var deadline: UInt64? {
        guard !inFront, !linksEnded, let since = awaySince else { return nil }
        return since &+ BluetoothLimits.awayLimit
    }
}

/// What the gate counted, as numbers only.
public struct BluetoothGateCounters: Equatable, Sendable {
    public var awayEdges = 0
    public var returns = 0
    /// Links and pending connects ended by the 180 s rule.
    public var linksEndedByAwayRule = 0
    public var connectsEndedByAwayRule = 0
    /// Advertisements dropped while away, and any other radio event dropped while the links were ended.
    public var advertisementsDroppedAway = 0
    public var eventsDroppedWhileEnded = 0
    /// Radio events received while away (not dropped, or dropped).
    public var eventsWhileAway = 0
    public var scanStartsMade = 0
    public var scanStartsHeld = 0
    public var longestAwayMilliseconds = 0

    public init() {}
}

/// Sits between the bridge and the radio (bridge → gate → radio; radio events → gate → bridge) and keeps the rules of a
/// run that the bridge and the radio do not know:
///
/// - The radio scans only while the application is in front. Leaving the front stops the radio's scan and keeps the
///   bridge's wish (the guest's scan stays enabled and hears nothing); advertisements that arrive while away are
///   dropped and counted; returning starts the scan again if it is still wanted. Every scan start the gate makes, and
///   every start it passes on, counts toward `BluetoothLimits.scanStartsPerSecond`: one beyond waits for the gate's
///   deadline, if it is still wanted.
/// - Away under `awayLimit`, links and pending connects stay and the bridge's calls pass through.
/// - Away that long or longer, the gate ends every live connect and link at the radio, drops what the radio then says
///   under those operations, and tells the bridge the radio is off: the bridge ends every link (reason 0x08) and keeps
///   the guest's creates pending. Until the application returns nothing but stops reaches the radio. Returning when
///   the limit has passed and no timer ran (the application was suspended) ends them first, in the same turn, and
///   then reports the radio on: the bridge issues the scan and each pending connect once.
/// - iOS Bluetooth that is off, resetting or unauthorized mid-run passes through as the radio's power. The gate never
///   reports `unknown` and never the same power twice in a row.
///
/// - The application leaving the front and returning are edges with the time they happened at, which the owner reads
///   where it learns of them (a queued edge can run long after it, in a suspended application). A need for the radio
///   that the bridge says while the application is away is held until it returns, and passed on then only if the
///   guest still wants something: the system's power alert is never raised from the background.
/// - The edges keep their own times, but radio work (a scan start, a need for the radio, the bridge's reissued scan and
///   connects) starts only while the latest state the owner submitted is in front too: a return that a later update
///   already replaced is recorded (its time, the links the rule ended) and starts nothing. The check of that state and
///   the call that starts the work are one step: the owner's next submission waits for the call, so none lands between
///   them.
///
/// The owner calls every method on the radio's queue. It reports to the bridge from its own entries (`update`,
/// `tick`), which are never inside a call of the bridge, and forwards the radio's events as they come.
public final class BluetoothRadioGate: BluetoothRadio, BluetoothRadioEvents {
    private let radio: any BluetoothRadio
    private let clock: () -> UInt64
    /// Runs the call it is given when the latest state the owner submitted is in front, and says whether it did; the
    /// owner's next submission waits until the call returns. A queued update can be served long after a later one was
    /// submitted, and the application can leave while the gate decides: the check and the call are one step.
    private let whileFront: (() -> Void) -> Bool
    /// The bridge; the gate holds it weakly (it holds the gate).
    public weak var events: (any BluetoothRadioEvents)?

    public private(set) var policy: BluetoothSessionPolicy
    public private(set) var counters = BluetoothGateCounters()
    /// iOS's power as the radio reported it, and what the bridge was last told.
    public private(set) var iosPower = RadioPower.unknown
    public private(set) var reportedPower = RadioPower.unknown
    /// The links are ended by the 180 s rule: nothing but stops reaches the radio.
    public private(set) var ended = false

    /// The bridge said the radio is needed while the application was away.
    private var needHeldWhileAway = false
    /// Whether the guest still wants something of the radio, and the bridge's means to say again that it needs the
    /// radio (`attach` sets both).
    private var stillWanted: (() -> Bool)?
    private var needWithdrawn: (() -> Void)?

    /// What the bridge wants of the scan, and what the radio was told.
    private var wantsScan = false
    private var wantsDuplicates = false
    private var radioScanning = false
    private var scanStarts: [UInt64] = []
    private var scanRetryAt: UInt64?

    private var connects: [RadioOperation: PeerKey] = [:]
    private var connected: Set<RadioOperation> = []
    private var discoveries: [RadioOperation: PeerKey] = [:]
    /// Operations the gate ended, whose answers are dropped (the most recent; a radio that keeps its contract says
    /// nothing under them).
    private var endedOperations: [RadioOperation] = []
    private static var endedKept: Int { 64 }

    public init(
        radio: any BluetoothRadio, clock: @escaping () -> UInt64, inFront: Bool = true,
        whileFront: @escaping (() -> Void) -> Bool = { call in
            call()
            return true
        }
    ) {
        self.radio = radio
        self.clock = clock
        self.whileFront = whileFront
        self.policy = BluetoothSessionPolicy(inFront: inFront)
    }

    /// Whether the radio may be asked to start work now: the application is in front, and no update that the owner
    /// already submitted says it left again. A look only: the call that starts work is made through `startingCall`.
    private var mayStart: Bool { policy.inFront && whileFront({}) }

    /// Makes a call that starts radio work (a scan, the system's manager), in the same step as the check that the
    /// application is in front by the latest state the owner submitted. Says whether the call was made.
    private func startingCall(_ call: () -> Void) -> Bool { policy.inFront && whileFront(call) }

    // MARK: The owner's entries

    /// Makes `bridge` the one the gate reports to and asks about the guest's wants.
    public func attach(_ bridge: BluetoothBridge) {
        events = bridge
        stillWanted = { [weak bridge] in bridge?.wantsRadio ?? false }
        needWithdrawn = { [weak bridge] in bridge?.radioNeedWithdrawn() }
    }

    /// Lets go of the bridge.
    public func detach() {
        events = nil
        stillWanted = nil
        needWithdrawn = nil
    }

    /// The application came to the front or left it, at `time` (the owner's reading of the clock when it learned of
    /// the edge; the gate's own when none is given).
    public func update(front: Bool, at time: UInt64? = nil) {
        guard let edge = policy.setFront(front, now: time ?? clock()) else { return }
        switch edge {
        case .leftFront:
            counters.awayEdges += 1
            stopScan()
        case .returned(let awayFor, let limitReached):
            counters.returns += 1
            counters.longestAwayMilliseconds = max(
                counters.longestAwayMilliseconds, Int(clamping: awayFor / BluetoothLimits.nanosecondsPerMillisecond))
            // Suspended past the limit with no timer: the links end before anything else happens.
            if limitReached, !ended { endLinks() }
            // A later update already says the application is away again: this return is recorded, and starts
            // nothing (the scan and the need wait for the return that stands).
            guard mayStart else { return }
            let wasEnded = ended
            ended = false
            if wasEnded {
                reportPower()
            } else {
                resumeScan()
            }
            passOnHeldNeed()
        }
    }

    /// The need the bridge said while the application was away: passed on if the guest still wants something, and
    /// otherwise withdrawn, so that the bridge says it again when the guest wants something.
    private func passOnHeldNeed() {
        guard needHeldWhileAway else { return }
        needHeldWhileAway = false
        if stillWanted?() ?? true {
            // An update that left meanwhile keeps the need held for the return that stands.
            if !startingCall({ radio.radioNeeded() }) { needHeldWhileAway = true }
        } else {
            needWithdrawn?()
        }
    }

    /// The time `tick` next has work, or nil.
    public var nextDeadline: UInt64? {
        [policy.deadline, scanRetryAt].compactMap { $0 }.min()
    }

    public func tick() {
        let now = clock()
        if policy.linksDue(now: now) { endLinks() }
        if let due = scanRetryAt, now >= due {
            scanRetryAt = nil
            resumeScan()
        }
    }

    // MARK: The 180 s rule

    private func endLinks() {
        policy.linksWereEnded()
        ended = true
        for (operation, peer) in connects.sorted(by: { $0.key.raw < $1.key.raw }) {
            if connected.contains(operation) {
                counters.linksEndedByAwayRule += 1
                radio.disconnect(peer, operation)
            } else {
                counters.connectsEndedByAwayRule += 1
                radio.cancelConnect(peer, operation)
            }
            remember(operation)
        }
        for operation in discoveries.keys { remember(operation) }
        connects.removeAll()
        connected.removeAll()
        discoveries.removeAll()
        // The radio is off for the bridge until the application returns: it ends every link and keeps the creates.
        reportPower()
    }

    private func remember(_ operation: RadioOperation) {
        endedOperations.append(operation)
        if endedOperations.count > Self.endedKept { endedOperations.removeFirst(endedOperations.count - Self.endedKept) }
    }

    // MARK: Power

    private func reportPower() {
        let effective: RadioPower = ended && iosPower == .on ? .off : iosPower
        guard effective != .unknown, effective != reportedPower else { return }
        reportedPower = effective
        events?.radioPower(effective)
    }

    public func radioPower(_ power: RadioPower) {
        counters.eventsWhileAway += policy.inFront ? 0 : 1
        iosPower = power
        // What the radio held ends when it leaves `on`, and the bridge forgets its own operations then and asks again
        // at `on`: nothing of before stays here to be started, counted or ended later.
        if power != .on { forgetTheBridgesWork() }
        reportPower()
    }

    /// Forgets the scan (its wish, its retry and the radio's own scan, which stops with the power), the connects, the
    /// links and the discoveries.
    private func forgetTheBridgesWork() {
        radioScanning = false
        wantsScan = false
        wantsDuplicates = false
        scanRetryAt = nil
        connects.removeAll()
        connected.removeAll()
        discoveries.removeAll()
    }

    /// How many operations the gate holds (for the tests).
    var trackedOperations: Int { connects.count + discoveries.count }

    // MARK: The scan

    private func stopScan() {
        guard radioScanning else { return }
        radioScanning = false
        radio.setScanning(false, allowDuplicates: false)
    }

    /// Starts the scan the bridge wants, if the rules allow: in front, the radio on, the links not ended.
    private func resumeScan() {
        guard wantsScan, mayStart, !ended, iosPower == .on, reportedPower == .on else { return }
        startScan()
    }

    private func startScan() {
        let now = clock()
        scanStarts.removeAll { now >= $0 && now - $0 >= BluetoothLimits.nanosecondsPerSecond }
        guard scanStarts.count < BluetoothLimits.scanStartsPerSecond else {
            counters.scanStartsHeld += 1
            scanRetryAt = (scanStarts.first ?? now) &+ BluetoothLimits.nanosecondsPerSecond
            return
        }
        // An update that left meanwhile starts nothing, and counts nothing: the return that stands starts the scan.
        _ = startingCall {
            scanRetryAt = nil
            scanStarts.append(now)
            counters.scanStartsMade += 1
            radioScanning = true
            radio.setScanning(true, allowDuplicates: wantsDuplicates)
        }
    }

    // MARK: BluetoothRadio (the bridge's calls)

    public func radioNeeded() {
        // Away, the need waits for the return: the radio's manager (and the system's power alert) is made in front.
        if !startingCall({ radio.radioNeeded() }) { needHeldWhileAway = true }
    }

    public func setScanning(_ on: Bool, allowDuplicates: Bool) {
        wantsScan = on
        wantsDuplicates = allowDuplicates
        guard on else {
            scanRetryAt = nil
            stopScan()
            return
        }
        // Away, or ended by the away rule, the wish waits for the application's return.
        guard mayStart, !ended else { return }
        startScan()
    }

    public func connect(_ peer: PeerKey, _ operation: RadioOperation) {
        guard !ended else { return }
        connects[operation] = peer
        radio.connect(peer, operation)
    }

    public func cancelConnect(_ peer: PeerKey, _ operation: RadioOperation) {
        connects[operation] = nil
        connected.remove(operation)
        radio.cancelConnect(peer, operation)
    }

    public func disconnect(_ peer: PeerKey, _ operation: RadioOperation) {
        connects[operation] = nil
        connected.remove(operation)
        discoveries = discoveries.filter { $0.value != peer }
        radio.disconnect(peer, operation)
    }

    public func discover(_ peer: PeerKey, _ operation: RadioOperation) {
        guard !ended else { return }
        discoveries[operation] = peer
        radio.discover(peer, operation)
    }

    public func read(_ peer: PeerKey, _ attribute: AttributeID) {
        guard !ended else { return }
        radio.read(peer, attribute)
    }

    public func write(_ peer: PeerKey, _ attribute: AttributeID, _ value: [UInt8], withResponse: Bool) {
        guard !ended else { return }
        radio.write(peer, attribute, value, withResponse: withResponse)
    }

    public func setNotify(_ peer: PeerKey, _ characteristic: AttributeID, _ on: Bool) {
        // A change that ends a subscription is a stop.
        guard !ended || !on else { return }
        radio.setNotify(peer, characteristic, on)
    }

    public func readRSSI(_ peer: PeerKey) {
        guard !ended else { return }
        radio.readRSSI(peer)
    }

    public func canSendWriteWithoutResponse(_ peer: PeerKey) -> Bool {
        !ended && radio.canSendWriteWithoutResponse(peer)
    }

    public func maximumWriteLength(_ peer: PeerKey, withResponse: Bool) -> Int {
        radio.maximumWriteLength(peer, withResponse: withResponse)
    }

    // MARK: BluetoothRadioEvents (the radio's events)

    /// Whether an event is dropped: the gate has ended its operation, or the links are ended.
    private func dropsOperation(_ operation: RadioOperation) -> Bool {
        endedOperations.contains(operation)
    }

    public func radioAdvertisement(_ advertisement: Advertisement) {
        guard policy.inFront else {
            counters.eventsWhileAway += 1
            counters.advertisementsDroppedAway += 1
            return
        }
        events?.radioAdvertisement(advertisement)
    }

    /// Passes an event that is not about a connect or a discovery, unless the links are ended.
    private func pass(_ body: (any BluetoothRadioEvents) -> Void) {
        if !policy.inFront { counters.eventsWhileAway += 1 }
        guard !ended else {
            counters.eventsDroppedWhileEnded += 1
            return
        }
        if let events { body(events) }
    }

    public func radioConnected(_ peer: PeerKey, _ operation: RadioOperation) {
        guard !dropsOperation(operation) else { return }
        if connects[operation] != nil { connected.insert(operation) }
        pass { $0.radioConnected(peer, operation) }
    }

    public func radioConnectFailed(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError) {
        guard !dropsOperation(operation) else { return }
        connects[operation] = nil
        connected.remove(operation)
        pass { $0.radioConnectFailed(peer, operation, error) }
    }

    public func radioDisconnected(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError?) {
        guard !dropsOperation(operation) else { return }
        connects[operation] = nil
        connected.remove(operation)
        discoveries = discoveries.filter { $0.value != peer }
        pass { $0.radioDisconnected(peer, operation, error) }
    }

    public func radioDiscovered(_ peer: PeerKey, _ operation: RadioOperation, _ result: Result<AttributeTree, RadioError>) {
        guard !dropsOperation(operation) else { return }
        discoveries[operation] = nil
        pass { $0.radioDiscovered(peer, operation, result) }
    }

    public func radioServicesChanged(_ peer: PeerKey) {
        pass { $0.radioServicesChanged(peer) }
    }

    public func radioValue(_ peer: PeerKey, _ attribute: AttributeID, _ result: Result<[UInt8], RadioError>) {
        pass { $0.radioValue(peer, attribute, result) }
    }

    public func radioWrote(_ peer: PeerKey, _ attribute: AttributeID, _ error: RadioError?) {
        pass { $0.radioWrote(peer, attribute, error) }
    }

    public func radioNotifyState(_ peer: PeerKey, _ characteristic: AttributeID, _ error: RadioError?) {
        pass { $0.radioNotifyState(peer, characteristic, error) }
    }

    public func radioReadyToWriteWithoutResponse(_ peer: PeerKey) {
        pass { $0.radioReadyToWriteWithoutResponse(peer) }
    }

    public func radioRSSI(_ peer: PeerKey, _ rssi: Int8) {
        pass { $0.radioRSSI(peer, rssi) }
    }
}
