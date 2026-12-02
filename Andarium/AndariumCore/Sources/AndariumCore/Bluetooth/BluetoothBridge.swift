// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The layer between the HCI controller and the radio: it implements the
/// controller's `HciLinkLayer` (addresses and handles) on top of a
/// `BluetoothRadio` (peer keys and attributes), and turns the radio's events
/// into the controller's `HciLinkEvents`.
///
/// ```text
/// HciController  ⇄  BluetoothBridge  ⇄  BluetoothRadio (Core Bluetooth, or a scripted radio)
///   addresses,        peer keys, L2CAP fixed channels,
///   handles, ACL      the attribute bridge, advertising data
/// ```
///
/// Like the controller it has no queue, timer or socket of its own: its owner
/// calls every method on the controller's queue, calls `tick` when
/// `nextDeadline` passes, and gives it `post`, which runs a closure later on that
/// same queue, outside every call of the controller and of the bridge.
///
/// The controller's seam rules shape it:
/// - Nothing is told to the controller from inside a call it made to the
///   bridge: every result (an advertisement, a connect, an ended link, a PDU
///   for the guest) is queued and run by `post`, in order.
/// - What the controller refuses stays here: a link keeps its PDUs, in order,
///   and offers them again from `post` when the controller says `outputRoom`
///   (or when something new is queued and the controller has not refused).
/// - A radio that calls back from inside one of the bridge's calls is
///   tolerated: its event waits until that call has returned.
public final class BluetoothBridge: HciLinkLayer, BluetoothRadioEvents {
    /// What a connect asked of the radio is waiting for.
    private enum AttemptState {
        case connecting
        /// The radio connected; the controller has not been told yet.
        case connected
        /// The radio lost the peer between its connect and the controller being told.
        case lost
        /// The radio failed the connect; the controller has not been told yet (the guest may cancel before).
        case failed
    }

    private struct Attempt {
        var peer: PeerKey
        /// The radio operation of this connect; nil while the radio has none (it was not asked yet, or it lost power).
        var operation: RadioOperation?
        var state: AttemptState
    }

    private enum ScanState { case off, learning, full }

    private let radio: any BluetoothRadio
    private let clock: () -> UInt64
    private let post: (@escaping () -> Void) -> Void
    /// The controller; the bridge holds it weakly (it holds the bridge).
    public weak var events: (any HciLinkEvents)?

    private var peers: PeerTable
    private let stats = BridgeCounterBox()
    private var links: [UInt16: BridgeLink] = [:]
    private var linksByPeer: [PeerKey: BridgeLink] = [:]
    private var attempts: [HciConnectAttempt: Attempt] = [:]
    private var attemptByPeer: [PeerKey: HciConnectAttempt] = [:]
    /// The last radio operation given out: each connect and each discovery gets the next. Kept for the run.
    private var lastOperation: UInt64 = 0
    private var wanted: [HciAddress] = []
    private var guestScanning = false
    /// The scan the bridge wants (the guest's, or one that only learns a key), and the one the radio was told.
    private var scanState = ScanState.off
    private var radioScan = ScanState.off
    /// When the radio's scan was last started, newest last, at most `scanStartsPerSecond` kept: the limit holds
    /// here, whoever asks for a start (the guest, a connect that learns a key, the radio's power returning).
    private var scanStarts: [UInt64] = []
    /// When a start that the limit held can be made.
    private var scanRetryAt: UInt64?
    private var power = RadioPower.unknown
    /// The radio was told once that the guest needs it (while it had not reported).
    private var radioAsked = false

    /// Posted work. A sighting that a pending connect waits for says whose it is, so that a connect the guest cancels
    /// takes it back.
    private struct OutboxItem {
        var work: () -> Void
        var sighting: HciAddress?
    }

    private var outbox: [OutboxItem] = []
    private var flushScheduled = false
    private var flushing = false
    private var pumpQueued = false
    /// The controller refused a PDU and has not told that there is room.
    private var blockedOnRoom = false
    private var servedAfter: UInt16 = 0
    private var depth = 0
    /// What a state event is about: the radio's power, or a kind of event for a peer. Of each the radio's latest says
    /// what is true, so one that waits for the same thing is replaced.
    private enum StateKey: Hashable {
        case power
        case connect(PeerKey, RadioOperation)
        case disconnect(PeerKey, RadioOperation)
        case ready(PeerKey)
        case discovery(PeerKey, RadioOperation)
        case servicesChanged(PeerKey)
        case rssi(PeerKey)
        /// The answer to the write a link has in service, and to a subscription of a characteristic: each is kept only
        /// while the link waits for it (the door asks), so what is kept for a link is what it has in flight.
        case wrote(PeerKey, AttributeID)
        case notifyState(PeerKey, AttributeID)
    }

    /// What the radio said of its power inside a call, as what it comes to: the first power that left `on`, which
    /// ends the links and the radio's operations, and the last, which says what is wanted of the radio now. `off`
    /// then `on` in one batch is both.
    private struct PendingPower {
        var leave: RadioPower?
        var final: RadioPower
    }

    private struct DeferredEvent {
        var state: StateKey?
        /// What the event keeps besides itself, by its own count.
        var bytes: Int
        /// Nil once a later event for the same state replaced this one.
        var body: (() -> Void)?
    }

    /// Events the radio sent from inside a call, in order, and where the one for each state waits.
    private var deferredEvents: [DeferredEvent] = []
    private var deferredAt: [StateKey: Int] = [:]
    private var deferredReplaced = 0
    /// The events that are not state admitted since the outermost call began.
    private var deferredDataAdmitted = 0
    /// The wanted addresses whose sighting was admitted at the door since the outermost call began, past the bound of
    /// the events that are not state: one for each wanted address, as the reports are kept apart for them.
    private var deferredWanted: Set<HciAddress> = []
    private var pendingPower: PendingPower?
    /// Advertisement reports waiting in the outbox for the post.
    private var reportsQueued = 0
    /// The wanted addresses whose sighting waits in the outbox apart from that count: a connect waits for it.
    private var wantedReports: Set<HciAddress> = []

    /// `salt` is the installation's Bluetooth salt, which the addresses of the
    /// peers derive from. `clock` is a monotonic time in nanoseconds, the
    /// controller's own. `post` runs a closure later on the controller's queue.
    public init(
        radio: any BluetoothRadio, salt: [UInt8], clock: @escaping () -> UInt64, post: @escaping (@escaping () -> Void) -> Void
    ) {
        self.radio = radio
        self.clock = clock
        self.post = post
        self.peers = PeerTable(salt: salt)
    }

    init(
        radio: any BluetoothRadio, clock: @escaping () -> UInt64, post: @escaping (@escaping () -> Void) -> Void, peers: PeerTable
    ) {
        self.radio = radio
        self.clock = clock
        self.post = post
        self.peers = peers
    }

    // MARK: Observation

    public var counters: BluetoothBridgeCounters {
        var counters = stats.value
        counters.peerCollisions = peers.collisions
        counters.peerEvictions = peers.evictions
        return counters
    }

    /// Links and peers the bridge holds, for the bug report and the tests.
    public var linkCount: Int { links.count }
    public var peerCount: Int { peers.count }

    /// The time `tick` next has work, or nil: with no link waiting on a discovery,
    /// a radio transaction or an indication, the bridge asks for no wake.
    public var nextDeadline: UInt64? {
        (links.values.compactMap { $0.att.nextDeadline } + [scanRetryAt].compactMap { $0 }).min()
    }

    /// What the bridge holds, by its own count: the peers, each link's queues, table
    /// and caches, the attempts and what waits to be run.
    public var memoryUse: Int {
        let peerBytes = peers.count * 724
        return peerBytes + links.values.reduce(0) { $0 + $1.memoryUse } + attempts.count * 160
            + outbox.count * 96 + deferredEvents.reduce(0) { $0 + ($1.body == nil ? 0 : 96 + $1.bytes) } + 4096
    }

    // MARK: Entry points

    /// Every call of the controller and of the radio runs inside one. Radio events that arrive while another
    /// call is on the stack wait until it has returned; the controller is told only from `post`.
    private func entry<T>(_ body: () -> T) -> T {
        depth += 1
        let result = body()
        depth -= 1
        if depth == 0 {
            runDeferredEvents()
            scheduleFlush()
        }
        return result
    }

    /// A radio's event. `data` marks what is not state (an advertisement, a value): while a call is on the stack
    /// only `deferredRadioEvents` of those are admitted, and the rest are counted and dropped before anything is
    /// kept of them. State is never dropped, and it is kept as its latest: an event with a `state` replaces the one
    /// that waits for the same thing, so a radio repeating itself from inside a call adds nothing. An event that is
    /// not `live` (about a peer, an operation or an attribute the bridge waits for nothing from) can change nothing:
    /// it is counted and dropped at the door, before anything is kept of it, and it replaces nothing. `bytes` is what
    /// the event keeps, which the bridge's memory count includes.
    private func radioEvent(
        data: Bool = false, state: StateKey? = nil, live: Bool = true, bytes: Int = 0, _ body: @escaping () -> Void
    ) {
        guard depth > 0 else {
            entry(body)
            return
        }
        guard live else {
            stats.value.radioStale += 1
            return
        }
        if data {
            guard deferredDataAdmitted < BluetoothLimits.deferredRadioEvents else {
                stats.value.radioEventsDropped += 1
                return
            }
            deferredDataAdmitted += 1
        }
        if let state {
            if let older = deferredAt[state] {
                deferredEvents[older].body = nil
                deferredReplaced += 1
            }
            deferredAt[state] = deferredEvents.count
        }
        deferredEvents.append(DeferredEvent(state: state, bytes: bytes, body: body))
        if deferredReplaced > BluetoothLimits.deferredRadioEvents { compactDeferredEvents() }
    }

    /// Drops the places of the events that were replaced.
    private func compactDeferredEvents() {
        deferredEvents.removeAll { $0.body == nil }
        deferredAt.removeAll(keepingCapacity: true)
        for (index, event) in deferredEvents.enumerated() { if let state = event.state { deferredAt[state] = index } }
        deferredReplaced = 0
    }

    private func runDeferredEvents() {
        depth += 1
        defer { depth -= 1 }
        while !deferredEvents.isEmpty {
            // What the events do may make the radio speak again from inside a call: that waits for the next round.
            let round = deferredEvents
            deferredEvents = []
            deferredAt = [:]
            deferredReplaced = 0
            for event in round { event.body?() }
        }
        deferredDataAdmitted = 0
        deferredWanted.removeAll()
    }

    private func scheduleFlush() {
        guard !outbox.isEmpty, !flushScheduled, !flushing else { return }
        flushScheduled = true
        post { [weak self] in self?.flush() }
    }

    private func flush() {
        flushScheduled = false
        guard !flushing, depth == 0 else { return scheduleFlush() }
        flushing = true
        defer { flushing = false }
        // Each piece of posted work runs as a call of the bridge: a radio that answers from inside what the work
        // asks of it is heard after the work has returned, as for the controller's own calls.
        while !outbox.isEmpty {
            let item = outbox.removeFirst()
            entry { item.work() }
        }
    }

    /// Runs `work` from `post`: never inside a call of the controller or the bridge.
    private func later(sighting: HciAddress? = nil, _ work: @escaping () -> Void) {
        outbox.append(OutboxItem(work: work, sighting: sighting))
    }

    // MARK: The layer the controller sees

    public func setScanning(_ on: Bool) {
        entry {
            guestScanning = on
            updateRadioScan()
        }
    }

    public func setWanted(_ addresses: [HciAddress]) {
        entry {
            wanted = addresses
            // A sighting that waits for the post for a connect the guest has cancelled is nobody's: it goes, and its
            // reservation with it, so what waits is never more than what is wanted.
            let retired = wantedReports.subtracting(addresses)
            if !retired.isEmpty {
                wantedReports.subtract(retired)
                outbox.removeAll { $0.sighting.map(retired.contains) ?? false }
            }
            updateRadioScan()
        }
    }

    public func connect(_ address: HciAddress, attempt: HciConnectAttempt) -> Bool {
        entry {
            guard let peer = peers.key(for: address), linksByPeer[peer] == nil else { return false }
            // The older attempt for a peer is over: the controller starts one only after ending the last.
            if let older = attemptByPeer[peer] { dropAttempt(older, radioCancel: true) }
            attempts[attempt] = Attempt(peer: peer, operation: nil, state: .connecting)
            attemptByPeer[peer] = attempt
            issue(attempt)
            return true
        }
    }

    public func cancelConnect(_ attempt: HciConnectAttempt) {
        entry { dropAttempt(attempt, radioCancel: true) }
    }

    private func newOperation() -> RadioOperation {
        lastOperation &+= 1
        return RadioOperation(raw: lastOperation)
    }

    /// Asks the radio for an attempt's connect, once: only while the radio is on, and only an attempt it does not
    /// hold (a connect the radio lost with its power is asked again, under a new operation).
    private func issue(_ id: HciConnectAttempt) {
        guard var attempt = attempts[id], attempt.state == .connecting, attempt.operation == nil else { return }
        guard power == .on else { return needRadio() }
        let operation = newOperation()
        attempt.operation = operation
        attempts[id] = attempt
        radio.connect(attempt.peer, operation)
    }

    /// Forgets an attempt. What the radio was asked for it is cancelled, by its operation: whatever the radio
    /// still says under that operation is stale and ignored.
    private func dropAttempt(_ attempt: HciConnectAttempt, radioCancel: Bool) {
        guard let dropped = attempts.removeValue(forKey: attempt) else { return }
        if attemptByPeer[dropped.peer] == attempt { attemptByPeer[dropped.peer] = nil }
        guard radioCancel else { return }
        switch dropped.state {
        case .connecting:
            if let operation = dropped.operation { radio.cancelConnect(dropped.peer, operation) }
        case .connected:
            if let operation = dropped.operation { radio.disconnect(dropped.peer, operation) }
        case .lost, .failed:
            break
        }
    }

    public func disconnect(handle: UInt16) {
        entry {
            guard let link = links[handle] else { return }
            remove(link)
            if !link.radioGone { radio.disconnect(link.peer, link.connectOperation) }
        }
    }

    public func sendACL(handle: UInt16, boundary: UInt8, data: [UInt8]) -> HciACLDisposition {
        entry {
            guard let link = links[handle] else { return .consumed }
            var disposition = HciACLDisposition.consumed
            for item in link.reassembler.feed(boundary: boundary, data: data) {
                switch item {
                case .dropped:
                    noteDrop(link)
                case .pdu(let channel, let payload):
                    if serve(link, channel: channel, payload: payload) == .held { disposition = .held }
                }
                guard links[handle] === link else { break }
            }
            return disposition
        }
    }

    public func readRSSI(handle: UInt16) {
        entry {
            guard let link = links[handle], !link.radioGone else { return }
            radio.readRSSI(link.peer)
        }
    }

    public func outputRoom() {
        entry {
            blockedOnRoom = false
            requestPump()
        }
    }

    /// Drops links, attempts, wanted addresses and the scan; the peers' keys stay (`streamChanged`).
    public func reset() {
        entry {
            // What was posted and is discarded held reservations of the bounds: they go with it.
            outbox.removeAll()
            reportsQueued = 0
            wantedReports.removeAll()
            pumpQueued = false
            blockedOnRoom = false
            for link in links.values { radio.disconnect(link.peer, link.connectOperation) }
            links.removeAll()
            linksByPeer.removeAll()
            for (_, attempt) in attempts {
                guard let operation = attempt.operation else { continue }
                switch attempt.state {
                case .connecting: radio.cancelConnect(attempt.peer, operation)
                case .connected: radio.disconnect(attempt.peer, operation)
                case .lost, .failed: break
                }
            }
            attempts.removeAll()
            attemptByPeer.removeAll()
            wanted = []
            guestScanning = false
            updateRadioScan()
        }
    }

    /// The stream to the guest was opened or closed: the owner calls this beside the controller's `streamOpened`
    /// and `streamClosed`. The peers' keys outlive a Reset and the guest's OPEN and CLOSED (a peer that does not
    /// advertise can be connected again after the guest's Bluetooth is switched off and on), and go here.
    public func streamChanged() {
        entry {
            peers.removeAll()
            updateRadioScan()
        }
    }

    /// The owner's clock reached `nextDeadline`.
    public func tick() {
        entry {
            if let due = scanRetryAt, clock() >= due { reconcileScan() }
            for link in Array(links.values) where links[link.handle] === link { link.att.tick() }
        }
    }

    // MARK: Scanning

    private func updateRadioScan() {
        let learning = wanted.contains { peers.key(for: $0) == nil }
        scanState = guestScanning ? .full : (learning ? .learning : .off)
        reconcileScan()
    }

    /// The guest wants something of the radio: a scan, or a connect that is pending.
    public var wantsRadio: Bool { scanState != .off || !attempts.isEmpty }

    /// The need the bridge said was not passed on, and nothing is wanted now: the next want says it again.
    public func radioNeedWithdrawn() {
        radioAsked = false
    }

    /// The guest wants a scan or a connect, and the radio has not reported its power: it is told, once in the bridge's
    /// life, and what is wanted is held (with no timer of the bridge's own) until the radio says it is on. Nothing
    /// is asked of a radio that reports it is off, unauthorized or unsupported.
    private func needRadio() {
        guard power == .unknown, !radioAsked else { return }
        radioAsked = true
        radio.radioNeeded()
    }

    /// Tells the radio what the bridge wants of its scan. Nothing is asked of a radio that has not said it is
    /// on (it is told when it does), a stop is always made, and a start is made at most
    /// `scanStartsPerSecond` times a second: a start the limit holds is made by `tick`, if it is still wanted.
    private func reconcileScan() {
        scanRetryAt = nil
        if scanState != .off { needRadio() }
        guard power == .on, scanState != radioScan else { return }
        guard scanState != .off else {
            radioScan = .off
            radio.setScanning(false, allowDuplicates: false)
            return
        }
        let now = clock()
        let window = BluetoothLimits.nanosecondsPerSecond
        scanStarts.removeAll { now >= $0 && now - $0 >= window }
        guard scanStarts.count < BluetoothLimits.scanStartsPerSecond else {
            scanRetryAt = (scanStarts.first ?? now) &+ window
            return
        }
        scanStarts.append(now)
        radioScan = scanState
        radio.setScanning(true, allowDuplicates: scanState == .full)
    }

    // MARK: The radio

    public func radioPower(_ power: RadioPower) {
        guard depth > 0 else { return entry { applyPower(power) } }
        // Inside a call, what the radio says waits, as what it comes to: a power that left `on` is never lost to the
        // one that follows it, for the links and the radio's operations end with it.
        let before = pendingPower?.final ?? self.power
        var pending = pendingPower ?? PendingPower(leave: nil, final: power)
        if before == .on, power != .on, pending.leave == nil { pending.leave = power }
        pending.final = power
        pendingPower = pending
        radioEvent(state: .power) { [self] in
            guard let pending = pendingPower else { return }
            pendingPower = nil
            if let leave = pending.leave, leave != pending.final { applyPower(leave) }
            applyPower(pending.final)
        }
    }

    private func applyPower(_ power: RadioPower) {
        let before = self.power
        self.power = power
        guard before != power else { return }
        if power == .on {
            // The radio starts again: what the guest still wants is asked of it, each connect once.
            reconcileScan()
            for id in Array(attempts.keys) { issue(id) }
        } else if before == .on {
            // No radio, no links: they end as a link that timed out does. What the radio held of an attempt
            // is gone too: a connect it answered is lost (its news, already posted, reports a failure), one it
            // had not answered is asked again when the power returns.
            for link in Array(links.values) { end(link, reason: 0x08, tellRadio: false) }
            radioScan = .off
            scanRetryAt = nil
            for id in Array(attempts.keys) {
                switch attempts[id]?.state {
                case .connecting: attempts[id]?.operation = nil
                case .connected: attempts[id]?.state = .lost
                default: break
                }
            }
        }
    }

    public func radioAdvertisement(_ advertisement: Advertisement) {
        // What a report can carry is made at the door: nothing larger than a report waits among the deferred events.
        let synthesized = Advertising.synthesize(advertisement)
        let (peer, connectable, rssi) = (advertisement.peer, advertisement.connectable, advertisement.rssi)
        // The first sighting of a peer that a pending connect waits for is state, and is told so here, before the
        // bound of the events that are not state can drop it: that bound is full when it matters.
        let sighting = depth > 0 && deferredDataAdmitted >= BluetoothLimits.deferredRadioEvents && admitsSighting(of: peer)
        radioEvent(data: !sighting, bytes: synthesized.data.count + synthesized.scanResponse.count) { [self] in
            stats.value.advertisementsHeard += 1
            let known = peers.address(of: peer) != nil
            guard let address = peers.hear(peer, pinned: { pinnedKeys() }, wanted: wanted) else { return }
            // A wanted address that has a key now ends a scan that only learned it, also when the table was full
            // and the newcomer took the place of another peer.
            if !known, wanted.contains(address) { updateRadioScan() }
            stats.value.advertisingFieldsDropped += synthesized.dropped
            let report = HciAdvertisingReport(
                address: address, connectable: connectable, data: synthesized.data,
                scanResponse: synthesized.scanResponse, rssi: rssi)
            // The sighting of a peer that a pending connect waits for is state: the first of it that waits for the post
            // is kept whatever the queue holds, and reaches the connect (the controller asks again only at a sighting).
            if wanted.contains(address), !wantedReports.contains(address) {
                wantedReports.insert(address)
                later(sighting: address) { [weak self] in
                    self?.wantedReports.remove(address)
                    self?.events?.linkAdvertisement(report)
                }
                return
            }
            // Other reports wait for the post, and a radio may talk faster than the post runs: the rest are dropped.
            guard reportsQueued < BluetoothLimits.queuedAdvertisementReports else {
                stats.value.radioEventsDropped += 1
                return
            }
            reportsQueued += 1
            later { [weak self] in
                self?.reportsQueued -= 1
                self?.events?.linkAdvertisement(report)
            }
        }
    }

    /// Whether a peer is the first sighting of a wanted address that nothing waits with yet (an address not heard before
    /// is the one its key would have), once for each address until the deferred events have run.
    private func admitsSighting(of peer: PeerKey) -> Bool {
        guard !wanted.isEmpty else { return false }
        let address = peers.address(resolving: peer)
        guard wanted.contains(address), !wantedReports.contains(address) else { return false }
        return deferredWanted.insert(address).inserted
    }

    /// The keys that stay in the table besides the wanted ones: linked peers and peers of an open connect.
    /// It runs while the table is being changed, so it never reads the table.
    private func pinnedKeys() -> Set<PeerKey> {
        var keys = Set(linksByPeer.keys)
        keys.formUnion(attemptByPeer.keys)
        return keys
    }

    public func radioConnected(_ peer: PeerKey, _ operation: RadioOperation) {
        radioEvent(state: .connect(peer, operation), live: attemptOperation(of: peer) == operation) { [self] in
            guard let id = attemptByPeer[peer], var attempt = attempts[id], attempt.state == .connecting,
                attempt.operation == operation
            else {
                // A connect that was cancelled or is over, or one never asked for: counted and ignored. The radio has
                // ended what it made already (by the bridge's own cancel, or by its own attribution): nothing is asked.
                stats.value.radioStale += 1
                return
            }
            attempt.state = .connected
            attempts[id] = attempt
            later { [weak self] in self?.tellConnected(id) }
        }
    }

    /// The radio operation of the connect that the bridge holds for a peer, if the radio has it.
    private func attemptOperation(of peer: PeerKey) -> RadioOperation? {
        attemptByPeer[peer].flatMap { attempts[$0]?.operation }
    }

    /// Tells the controller that the radio connected an attempt, and makes the link if it takes it.
    private func tellConnected(_ id: HciConnectAttempt) {
        guard let attempt = attempts[id], let events else { return }
        switch attempt.state {
        case .lost:
            // The radio lost the peer before the controller was told: the attempt failed.
            dropAttempt(id, radioCancel: false)
            events.linkConnectFailed(id)
        case .connected:
            guard let operation = attempt.operation else { return }
            let peer = attempt.peer
            let handle = events.linkConnected(id)
            // A reset while the controller answered ended the attempt, and the radio link with it.
            guard let after = attempts[id] else { return }
            // The radio may have lost the peer, or its power, while the controller answered.
            let stands = after.state == .connected
            dropAttempt(id, radioCancel: false)
            guard let handle, stands, links[handle] == nil, linksByPeer[peer] == nil else {
                if stands { radio.disconnect(peer, operation) }
                if let handle, !stands { later { [weak self] in self?.events?.linkDisconnected(handle: handle, reason: 0x08) } }
                return
            }
            let link = BridgeLink(handle: handle, peer: peer, connectOperation: operation, bridge: self, stats: stats, clock: clock)
            links[handle] = link
            linksByPeer[peer] = link
        case .connecting, .failed:
            break
        }
    }

    /// Tells the controller of a connect the radio failed, unless the guest cancelled it meanwhile.
    private func tellFailed(_ id: HciConnectAttempt) {
        guard attempts[id]?.state == .failed else { return }
        dropAttempt(id, radioCancel: false)
        events?.linkConnectFailed(id)
    }

    public func radioConnectFailed(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError) {
        radioEvent(state: .connect(peer, operation), live: attemptOperation(of: peer) == operation) { [self] in
            guard let id = attemptByPeer[peer], let attempt = attempts[id], attempt.state == .connecting,
                attempt.operation == operation
            else {
                stats.value.radioStale += 1
                return
            }
            attempts[id]?.state = .failed
            later { [weak self] in self?.tellFailed(id) }
        }
    }

    public func radioDisconnected(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError?) {
        // The radio has lost the link of this operation: from now on nothing more is asked of the radio for it, though
        // the event itself waits for the call the radio spoke from inside to return.
        if let link = linksByPeer[peer], link.connectOperation == operation { link.radioLost() }
        let live = linksByPeer[peer]?.connectOperation == operation || attemptOperation(of: peer) == operation
        radioEvent(state: .disconnect(peer, operation), live: live) { [self] in
            if let link = linksByPeer[peer], link.connectOperation == operation {
                stats.value.linksEndedByRadio += 1
                end(link, reason: error.map(\.hciReason) ?? 0x16, tellRadio: false)
            } else if let id = attemptByPeer[peer], attempts[id]?.operation == operation, let state = attempts[id]?.state,
                state == .connected || state == .connecting
            {
                // The radio ended the connect: one it had answered is lost before the controller was told, one it had
                // not answered has failed.
                if state == .connected {
                    attempts[id]?.state = .lost
                } else {
                    attempts[id]?.state = .failed
                    later { [weak self] in self?.tellFailed(id) }
                }
            } else {
                stats.value.radioStale += 1
            }
        }
    }

    public func radioDiscovered(_ peer: PeerKey, _ operation: RadioOperation, _ result: Result<AttributeTree, RadioError>) {
        // Only the answer a link waits for is kept, and as the table it gives: the table's own bounds (the first
        // services it takes, the characteristics and descriptors that fit, the names it cuts, the omissions it
        // counts) are the bounds of what waits.
        guard let link = linksByPeer[peer], link.discovering == operation else {
            stats.value.radioStale += 1
            return
        }
        let table = result.map { AttTable(tree: $0) }
        var bytes = 0
        if case .success(let built) = table { bytes = built.memoryUse }
        radioEvent(state: .discovery(peer, operation), bytes: bytes) { [self] in
            forLink(peer) { $0.att.discovered(operation, table) }
        }
    }

    public func radioServicesChanged(_ peer: PeerKey) {
        radioEvent(state: .servicesChanged(peer), live: linksByPeer[peer] != nil) { [self] in
            forLink(peer) { $0.att.servicesChanged() }
        }
    }

    public func radioValue(_ peer: PeerKey, _ attribute: AttributeID, _ result: Result<[UInt8], RadioError>) {
        // What is kept of a value is bounded at the door: one more byte than the longest value, which says it was cut.
        var kept = result
        if case .success(let value) = result, value.count > BluetoothLimits.attributeValue + 1 {
            kept = .success(Array(value.prefix(BluetoothLimits.attributeValue + 1)))
        }
        radioEvent(data: true, live: linksByPeer[peer] != nil) { [self] in forLink(peer) { $0.att.radioValue(attribute, kept) } }
    }

    public func radioWrote(_ peer: PeerKey, _ attribute: AttributeID, _ error: RadioError?) {
        let live = linksByPeer[peer]?.att.awaitsWrite(attribute) ?? false
        radioEvent(state: .wrote(peer, attribute), live: live) { [self] in forLink(peer) { $0.att.radioWrote(attribute, error) } }
    }

    public func radioNotifyState(_ peer: PeerKey, _ characteristic: AttributeID, _ error: RadioError?) {
        let live = linksByPeer[peer]?.att.awaitsNotifyState(characteristic) ?? false
        radioEvent(state: .notifyState(peer, characteristic), live: live) { [self] in
            forLink(peer) { $0.att.radioNotifyState(characteristic, error) }
        }
    }

    public func radioReadyToWriteWithoutResponse(_ peer: PeerKey) {
        radioEvent(state: .ready(peer), live: attemptByPeer[peer] != nil || linksByPeer[peer] != nil) { [self] in
            forLink(peer) { $0.att.radioReady() }
        }
    }

    public func radioRSSI(_ peer: PeerKey, _ rssi: Int8) {
        radioEvent(state: .rssi(peer), live: linksByPeer[peer] != nil) { [self] in
            guard let link = linksByPeer[peer] else { return }
            let handle = link.handle
            later { [weak self] in self?.events?.linkRSSI(handle: handle, rssi: rssi) }
        }
    }

    /// Runs `body` for the link of a peer; an event for no link is counted and ignored.
    private func forLink(_ peer: PeerKey, _ body: (BridgeLink) -> Void) {
        guard let link = linksByPeer[peer] else {
            stats.value.radioStale += 1
            return
        }
        body(link)
    }

    // MARK: Links

    /// Takes a link out of the tables, with everything it holds.
    private func remove(_ link: BridgeLink) {
        guard links[link.handle] === link else { return }
        links[link.handle] = nil
        if linksByPeer[link.peer] === link { linksByPeer[link.peer] = nil }
        link.close()
    }

    /// Ends a link and tells the controller (a link the controller itself ended is not told).
    fileprivate func end(_ link: BridgeLink, reason: UInt8, tellRadio: Bool) {
        guard links[link.handle] === link else { return }
        remove(link)
        if tellRadio, !link.radioGone { radio.disconnect(link.peer, link.connectOperation) }
        let handle = link.handle
        later { [weak self] in self?.events?.linkDisconnected(handle: handle, reason: reason) }
    }

    /// An L2CAP drop on a link; the last of a window ends it.
    private func noteDrop(_ link: BridgeLink) {
        stats.value.l2capDrops += 1
        if link.l2capDrops.note(clock()) { violation(link) }
    }

    fileprivate func violation(_ link: BridgeLink) {
        guard links[link.handle] === link else { return }
        stats.value.linksEndedByViolation += 1
        end(link, reason: 0x08, tellRadio: true)
    }

    fileprivate func controlOverflow(_ link: BridgeLink) {
        guard links[link.handle] === link else { return }
        stats.value.controlQueueOverflows += 1
        violation(link)
    }

    /// Serves one PDU of a fixed channel.
    private func serve(_ link: BridgeLink, channel: UInt16, payload: [UInt8]) -> AttServer.Receipt {
        guard !payload.isEmpty else {
            noteDrop(link)
            return .consumed
        }
        switch channel {
        case L2capChannel.att:
            return link.att.receive(payload)
        case L2capChannel.signaling:
            if let answer = L2capSignaling.answer(payload) {
                stats.value.signalingAnswered += 1
                queueControl(link, channel: channel, payload: answer)
            }
        case L2capChannel.smp:
            switch link.smp.answer(payload, now: clock()) {
            case .refused(let pdu):
                stats.value.pairingRefused += 1
                queueControl(link, channel: channel, payload: pdu)
            case .suppressed:
                stats.value.pairingRefusalsSuppressed += 1
            case .ignored:
                break
            }
        default:
            noteDrop(link)
        }
        return .consumed
    }

    /// A signaling or pairing answer for the guest, never dropped silently. A link holds at most
    /// `controlResponsesQueued` of them while the output is full; a request that would need another
    /// ends the link, so that the guest can tell a failed bearer from a request still waiting for its answer.
    fileprivate func queueControl(_ link: BridgeLink, channel: UInt16, payload: [UInt8]) {
        guard link.controlQueued < BluetoothLimits.controlResponsesQueued else { return controlOverflow(link) }
        link.append(OutEntry(kind: .control, channel: channel, payload: payload))
        requestPump()
    }

    // MARK: Output toward the guest

    fileprivate func requestPump() {
        guard !pumpQueued else { return }
        pumpQueued = true
        later { [weak self] in self?.pump() }
    }

    /// Offers each link's PDUs to the controller in order, links in turn, until it refuses one (it says
    /// `outputRoom` when it can take more) or nothing is left.
    private func pump() {
        pumpQueued = false
        guard !blockedOnRoom, let events else { return }
        var progressed = true
        while progressed, !blockedOnRoom {
            progressed = false
            let order = links.keys.sorted()
            let start = order.firstIndex { $0 > servedAfter } ?? 0
            for handle in order[start...] + order[..<start] {
                guard let link = links[handle], let first = link.out.first else { continue }
                let framed = L2capChannel.frame(channel: first.channel, payload: first.payload)
                guard events.linkACL(handle: handle, pdu: framed) else {
                    blockedOnRoom = true
                    break
                }
                servedAfter = handle
                progressed = true
                guard links[handle] === link else { continue }
                link.taken(first)
            }
        }
    }

    // MARK: Used by the links

    fileprivate func radioCall(_ body: (any BluetoothRadio) -> Void) { body(radio) }

    fileprivate func releaseCredit(_ handle: UInt16) {
        later { [weak self] in self?.events?.linkReleaseCredit(handle: handle) }
    }

    /// A new discovery of a link: its operation, which the link holds before the radio is asked.
    fileprivate func discover(_ link: BridgeLink) -> RadioOperation {
        let operation = newOperation()
        link.discovering = operation
        radio.discover(link.peer, operation)
        return operation
    }
}

/// One PDU waiting for the guest.
struct OutEntry {
    var kind: AttOutKind
    var channel: UInt16
    var payload: [UInt8]
}

/// A link of the bridge: the guest's handle, the radio's peer, the L2CAP
/// reassembly and the queue toward the guest, and the ATT server.
final class BridgeLink: AttServerHost {
    let handle: UInt16
    let peer: PeerKey
    /// The radio operation of the connect that made this link: the radio names the link's end by it.
    let connectOperation: RadioOperation
    private unowned let bridge: BluetoothBridge
    private let stats: BridgeCounterBox
    var reassembler = L2capReassembler()
    var smp = SmpRefusal()
    var l2capDrops = DropWindow(limit: BluetoothLimits.l2capDropsBeforeDisconnect, window: BluetoothLimits.l2capDropWindow)
    private(set) var out: [OutEntry] = []
    private(set) var controlQueued = 0
    private var notificationsQueued = 0
    private var notificationBytes = 0
    private(set) var att: AttServer!
    private var open = true
    /// The operation of the discovery that is open: what the radio says of a discovery is kept only under it, and
    /// nothing is kept once the discovery has answered or been given up.
    fileprivate(set) var discovering: RadioOperation?
    /// The radio said the link is gone: nothing is asked of it for the link any more.
    private(set) var radioGone = false

    func radioLost() { radioGone = true }

    init(
        handle: UInt16, peer: PeerKey, connectOperation: RadioOperation, bridge: BluetoothBridge, stats: BridgeCounterBox,
        clock: @escaping () -> UInt64
    ) {
        self.handle = handle
        self.peer = peer
        self.connectOperation = connectOperation
        self.bridge = bridge
        self.stats = stats
        att = AttServer(host: self, stats: stats, clock: clock)
    }

    var memoryUse: Int {
        out.reduce(0) { $0 + $1.payload.count + 40 } + reassembler.pendingByteCount + att.memoryUse + 1024
    }

    func close() {
        open = false
        out.removeAll()
        controlQueued = 0
        notificationsQueued = 0
        notificationBytes = 0
        reassembler.reset()
    }

    func append(_ entry: OutEntry) {
        guard open else { return }
        switch entry.kind {
        case .control:
            controlQueued += 1
        case .notification:
            // The oldest notification goes first when the link holds too many.
            while notificationsQueued >= BluetoothLimits.notificationEntries
                || notificationBytes + entry.payload.count > BluetoothLimits.notificationBytes
            {
                guard let oldest = out.firstIndex(where: { $0.kind == .notification }) else { break }
                notificationBytes -= out[oldest].payload.count
                notificationsQueued -= 1
                out.remove(at: oldest)
                stats.value.notificationsDropped += 1
            }
            notificationsQueued += 1
            notificationBytes += entry.payload.count
        case .response, .indication:
            break
        }
        out.append(entry)
    }

    /// The controller took the first PDU.
    func taken(_ entry: OutEntry) {
        guard open, !out.isEmpty else { return }
        out.removeFirst()
        switch entry.kind {
        case .control:
            controlQueued -= 1
        case .notification:
            notificationsQueued -= 1
            notificationBytes -= entry.payload.count
            stats.value.notificationsSent += 1
        case .response:
            att.responseTaken()
        case .indication:
            att.indicationTaken()
        }
    }

    // MARK: AttServerHost

    // The radio is asked nothing for a link that has ended: work that was under way when it ended finds it closed.
    func attRead(_ id: AttributeID) {
        guard open, !radioGone else { return }
        bridge.radioCall { $0.read(peer, id) }
    }

    func attWrite(_ id: AttributeID, _ value: [UInt8], withResponse: Bool) {
        guard open, !radioGone else { return }
        bridge.radioCall { $0.write(peer, id, value, withResponse: withResponse) }
    }

    func attSetNotify(_ id: AttributeID, _ on: Bool) {
        guard open, !radioGone else { return }
        bridge.radioCall { $0.setNotify(peer, id, on) }
    }

    func attDiscover() -> RadioOperation {
        guard open, !radioGone else { return RadioOperation(raw: 0) }
        return bridge.discover(self)
    }

    func attDiscoveryOver() { discovering = nil }

    var attCanWriteWithoutResponse: Bool {
        guard open, !radioGone else { return false }
        var can = false
        bridge.radioCall { can = $0.canSendWriteWithoutResponse(peer) }
        return can
    }

    func attMaximumWriteLength(withResponse: Bool) -> Int {
        guard open, !radioGone else { return 0 }
        var length = 0
        bridge.radioCall { length = $0.maximumWriteLength(peer, withResponse: withResponse) }
        return length
    }

    func attSend(_ pdu: [UInt8], kind: AttOutKind) {
        if kind == .control, controlQueued >= BluetoothLimits.controlResponsesQueued { return bridge.controlOverflow(self) }
        append(OutEntry(kind: kind, channel: L2capChannel.att, payload: pdu))
        bridge.requestPumpFromLink()
    }

    func attReleaseCredit() { bridge.releaseCredit(handle) }

    func attDisconnect() { bridge.violation(self) }

    func attLinkEnds(_ error: RadioError) {
        bridge.endFromLink(self, reason: error.hciReason)
    }
}

extension BluetoothBridge {
    fileprivate func requestPumpFromLink() { requestPump() }

    fileprivate func endFromLink(_ link: BridgeLink, reason: UInt8) {
        end(link, reason: reason, tellRadio: true)
    }
}
