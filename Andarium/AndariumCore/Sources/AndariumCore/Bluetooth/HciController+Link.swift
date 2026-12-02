// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Scanning, connections, ACL data and credits: the controller's side of what
/// the layer below does (`HciLinkEvents`) and asks for (`HciLinkLayer`).
extension HciController {
    // MARK: Scanning

    /// Tells the layer below to scan, or to stop, as the guest's scan enable
    /// says. A start comes at most `scanStartsPerSecond` times a second (a
    /// guest that toggles fast waits for the next); a stop is at once.
    func applyScan() {
        let wanted = state.scanEnabled && ready && violation == nil
        guard wanted != state.radioScanning else {
            state.scanStartDeadline = nil
            return
        }
        guard wanted else {
            state.radioScanning = false
            state.scanStartDeadline = nil
            layer { $0.setScanning(false) }
            return
        }
        let now = clock()
        let gap = BluetoothLimits.nanosecondsPerSecond / UInt64(BluetoothLimits.scanStartsPerSecond)
        if let last = state.lastScanStart, now >= last, now - last < gap {
            state.scanStartDeadline = last + gap
            return
        }
        state.lastScanStart = now
        state.scanStartDeadline = nil
        state.radioScanning = true
        layer { $0.setScanning(true) }
    }

    // MARK: Advertisements

    public func linkAdvertisement(_ report: HciAdvertisingReport) {
        if deferIfReentrant({ [self] in linkAdvertisement(report) }) { return }
        enterCall()
        defer { leaveCall() }
        guard ready, violation == nil else { return }
        noteSighting(report.address)
        // A report belongs to the scan the radio runs: not to one whose start is still deferred.
        guard state.scanEnabled, state.radioScanning else { return }
        if state.scanFilterPolicy == 1, !state.acceptList.contains(report.address) { return }
        guard state.mask.allows(leSubevent: HciEventCode.LE.advertisingReport) else { return }
        deliverReports(of: report)
    }

    /// The reports of one advertisement. Its type follows from the kind of
    /// advertisement: connectable (0, ADV_IND), scannable (2, ADV_SCAN_IND: not
    /// connectable and with scan response bytes) or not (3). An active scan
    /// follows every connectable or scannable one with its scan response (4, empty
    /// when there is none), the second report of the same event; a passive scan
    /// has one report and no scan response. The duplicate filter, the rates and
    /// the output budget admit or drop the reports together.
    private func deliverReports(of report: HciAdvertisingReport) {
        let response = Array((report.scanResponse ?? []).prefix(31))
        let type: UInt8 = report.connectable ? 0x00 : (response.isEmpty ? 0x03 : 0x02)
        var entries = [HciEvents.AdvertisingEntry(type: type, address: report.address, data: report.data, rssi: report.rssi)]
        if state.scanActive, type != 0x03 {
            entries.append(HciEvents.AdvertisingEntry(type: 0x04, address: report.address, data: response, rssi: report.rssi))
        }
        guard outputByteCount < BluetoothLimits.outboundForReports else {
            counters.reportsDroppedByOutput += entries.count
            return
        }
        if state.filterDuplicates, state.duplicates.contains(report.address) { return }
        guard rate.admit(report.address, now: clock(), count: entries.count) else {
            counters.reportsDroppedByRate += entries.count
            return
        }
        if state.filterDuplicates { state.duplicates.insert(report.address) }
        emit(HciEvents.leAdvertisingReports(entries))
    }

    /// An address was heard: its time is kept (for the order of a procedure's
    /// candidates, whether or not it is on the accept list), and a candidate
    /// the layer did not know is asked again, now that it may.
    private func noteSighting(_ address: HciAddress) {
        sightings.note(address)
        guard state.pending?.candidates.first(where: { $0.address == address })?.state == .unknown else { return }
        setCandidate(address, .untried)
        fillSlots()
    }

    // MARK: Connecting

    func createLEConnection(_ p: [UInt8]) {
        let opcode: UInt16 = 0x200d
        let scanInterval = uint16(p, 0), scanWindow = uint16(p, 2)
        let policy = p[4], peerType = p[5], ownType = p[12]
        let minimum = uint16(p, 13), maximum = uint16(p, 15), latency = uint16(p, 17), timeout = uint16(p, 19)
        let scanRanges = (0x0004...0x4000).contains(scanInterval) && (0x0004...0x4000).contains(scanWindow)
            && scanWindow <= scanInterval
        guard scanRanges, policy <= 1, peerType <= 1, ownType <= 3,
            connectionParametersAreValid(minimum: minimum, maximum: maximum, latency: latency, timeout: timeout)
        else { return status(opcode, 0x12) }
        guard state.pending == nil else { return status(opcode, 0x0c) }
        let peer = HciAddress(type: peerType, bytes: Array(p[6..<12]))
        if policy == 0, state.links.values.contains(where: { $0.address == peer }) { return status(opcode, 0x0b) }
        status(opcode, 0)
        // A status that did not fit closed the stream and reset the layer: nothing is started after it.
        guard violation == nil else { return }
        // At the limit the procedure stays open all the same: the radio is not asked, no completion is
        // made, and the attempts begin when a link ends (`fillSlots`). A completion of the
        // controller's own would make the stack arm the connect again at once, without end.
        state.pending = HciPendingConnection(policy: policy, interval: maximum, latency: latency, timeout: timeout, candidates: [])
        if policy == 0 { state.pending?.candidates = [.init(address: peer, state: .untried, attempt: nil, failures: 0)] }
        // The layer learns what the procedure wants: the accept list, or the one peer.
        state.wanted = policy == 1 ? state.acceptList : [peer]
        let wanted = state.wanted
        layer { $0.setWanted(wanted) }
        fillSlots()
    }

    /// The procedure no longer wants anything: the layer is told.
    func endWanted() {
        guard !state.wanted.isEmpty else { return }
        state.wanted = []
        layer { $0.setWanted([]) }
    }

    /// Ends every radio attempt of the open procedure but the one of `winner`.
    func cancelAttempts(except winner: HciConnectAttempt? = nil) {
        guard let pending = state.pending else { return }
        for candidate in pending.candidates {
            // A seam fault in one cancel closed the stream and ended every attempt with it.
            guard violation == nil else { return }
            if candidate.state == .active, let attempt = candidate.attempt, attempt != winner {
                layer { $0.cancelConnect(attempt) }
            }
        }
    }

    /// `due` is when a candidate that is queued for a slot began to wait for it (now, unless its wait was due earlier).
    private func setCandidate(
        _ address: HciAddress, _ newState: HciPendingConnection.State, attempt: HciConnectAttempt? = nil, due: UInt64? = nil
    ) {
        guard let index = state.pending?.candidates.firstIndex(where: { $0.address == address }) else { return }
        state.pending?.candidates[index].state = newState
        state.pending?.candidates[index].attempt = newState == .active ? attempt : nil
        if newState == .untried { state.pending?.candidates[index].dueSince = due ?? clock() }
    }

    /// The next attempt number, or nil when the run has used them all.
    private func newAttempt() -> HciConnectAttempt? {
        guard nextAttempt <= UInt64(UInt32.max) else { return nil }
        defer { nextAttempt += 1 }
        return HciConnectAttempt(raw: UInt32(nextAttempt))
    }

    private var activeCandidates: Int {
        state.pending?.candidates.filter { $0.state == .active }.count ?? 0
    }

    /// A policy-1 procedure's candidates are the accept list's entries that
    /// are not linked, as of now: an entry whose link has ended since the
    /// procedure began joins them.
    private func refreshCandidates() {
        guard let pending = state.pending, pending.policy == 1 else { return }
        let linked = Set(state.links.values.map(\.address))
        let known = Set(pending.candidates.map(\.address))
        for entry in state.acceptList where !known.contains(entry) && !linked.contains(entry) {
            state.pending?.candidates.append(.init(address: entry, state: .untried, attempt: nil, failures: 0))
        }
    }

    /// Whether `left` is asked before `right`: a candidate that failed before
    /// (its retry is due) first, the one whose wait ended earlier among those,
    /// then the most recently heard, then the ones never heard in the order of
    /// the accept list.
    private func isAskedBefore(_ left: HciPendingConnection.Candidate, _ right: HciPendingConnection.Candidate) -> Bool {
        if (left.failures > 0) != (right.failures > 0) { return left.failures > 0 }
        if left.failures > 0, left.dueSince != right.dueSince { return left.dueSince < right.dueSince }
        let heardLeft = sightings.rank(left.address) ?? 0, heardRight = sightings.rank(right.address) ?? 0
        if heardLeft != heardRight { return heardLeft > heardRight }
        let listed = { (candidate: HciPendingConnection.Candidate) in
            self.state.acceptList.firstIndex(of: candidate.address) ?? Int.max
        }
        return listed(left) < listed(right)
    }

    /// Asks the layer below for the candidates that wait for a slot, while there
    /// is one: fewer than `links` links and than `pendingConnects` radio connects.
    /// The candidates are chosen as of now, in the order of now (what was heard
    /// since the procedure began, and the entries whose links ended, count).
    ///
    /// The slot of a candidate that failed passes to the next in line, and comes
    /// back for its retry: with every slot taken, the retry that is due ends the
    /// radio connect of the last candidate in line that never failed, which waits
    /// for the next free slot (its attempt is cancelled, not failed). So a retry
    /// is made when it is due, with at most `pendingConnects` radio connects.
    ///
    /// A retry that is due and finds every slot held by a candidate that failed
    /// before waits for the first slot that frees (a retry is never taken from
    /// another), keeps its failures and its place among the retries that wait
    /// (the earliest due first), and leaves a wake (`recheck`) until it has one.
    /// Its failures still count: its third ends the procedure with 0x3E naming it.
    func fillSlots() {
        refreshCandidates()
        while violation == nil, let pending = state.pending, state.links.count < BluetoothLimits.links,
            let next = pending.candidates.filter({ $0.state == .untried }).min(by: isAskedBefore)
        {
            if activeCandidates >= BluetoothLimits.pendingConnects {
                guard next.failures > 0,
                    let lent = pending.candidates.filter({ $0.state == .active && $0.failures == 0 }).max(by: isAskedBefore),
                    let attempt = lent.attempt
                else { break }
                setCandidate(lent.address, .untried)
                layer { $0.cancelConnect(attempt) }
                continue
            }
            ask(next.address)
            // It left the queue (it is active, unknown or held off), or the procedure ended: never asked twice.
            if state.pending?.candidates.first(where: { $0.address == next.address })?.state == .untried { break }
        }
        guard violation == nil, state.pending != nil else { return }
        let waiting = state.pending?.candidates.contains { $0.state == .untried && $0.failures > 0 } ?? false
        if !waiting {
            state.pending?.recheck = nil
        } else if state.pending?.recheck == nil {
            state.pending?.recheck = clock() &+ BluetoothLimits.connectRetryDelays[0]
        }
    }

    /// Asks the layer below to connect a candidate that has a slot: at once,
    /// unless the guest just disconnected the peer. A peer the layer does not
    /// know is not asked about again until it is heard.
    private func ask(_ address: HciAddress) {
        if let until = heldOffUntil(address) { return setCandidate(address, .waiting(until)) }
        guard let token = newAttempt() else { return violate(.seamFault) }
        setCandidate(address, .active, attempt: token)
        let known = layer { $0.connect(address, attempt: token) } ?? false
        // The layer holds no attempt for a peer it does not know: it is asked when heard.
        if !known, state.pending?.candidates.first(where: { $0.address == address })?.state == .active {
            setCandidate(address, .unknown)
        }
    }

    /// The candidates whose wait is over are queued for a slot.
    func startDuePending(now: UInt64) {
        guard let pending = state.pending else { return }
        for candidate in pending.candidates {
            if case .waiting(let until) = candidate.state, now >= until { setCandidate(candidate.address, .untried, due: until) }
        }
        // The wake of a retry that waits for a slot has come: it is looked at again, and leaves the next.
        if let recheck = pending.recheck, now >= recheck { state.pending?.recheck = nil }
        fillSlots()
    }

    /// When a peer may be connected again, if it is held off now. A peer with
    /// an entry waits for its own; any other waits for `holdOffFloor`.
    private func heldOffUntil(_ address: HciAddress) -> UInt64? {
        let now = clock()
        heldOff.removeAll { $0.until <= now }
        let until = max(heldOff.first { $0.address == address }?.until ?? 0, holdOffFloor)
        return until > now ? until : nil
    }

    /// The peer was disconnected by the guest and is not connected again for a
    /// second. The table holds `disconnectedPeers` entries: when a live one must
    /// go for room, its end becomes `holdOffFloor`, which holds every peer
    /// without an entry until then. A peer never connects early; at worst
    /// another peer waits up to one second, and only while the table is full of
    /// disconnects less than a second old.
    func holdOff(_ address: HciAddress) {
        let now = clock()
        heldOff.removeAll { $0.until <= now || $0.address == address }
        if heldOff.count >= BluetoothLimits.disconnectedPeers {
            holdOffFloor = max(holdOffFloor, heldOff.removeFirst().until)
        }
        heldOff.append((address, now &+ BluetoothLimits.reconnectHoldOff))
    }

    public func linkConnected(_ attempt: HciConnectAttempt) -> UInt16? {
        // A result from inside a layer call is not taken: the layer disconnects that radio link, and the
        // attempt counts as failed once the call that made it has returned (so it is asked again on the
        // retry schedule, and does not stay active for an attempt that is over).
        if layerDepth > 0 {
            _ = deferIfReentrant { [self] in linkConnectFailed(attempt) }
            return nil
        }
        enterCall()
        let handle = publishWinner(attempt)
        // What the layer said while it was answered runs now, before the answer is given: a close it
        // causes (a seam fault) ends the link, and the owner hears of it when this entry point returns.
        drainDeferred()
        let published = handle.flatMap { violation == nil && state.links[$0] != nil ? $0 : nil }
        leaveCall()
        return published
    }

    /// True while `attempt` is still the active attempt of the open procedure of this stream. Attempt
    /// numbers are not used again, so nothing but that attempt satisfies it.
    private func isActive(_ attempt: HciConnectAttempt) -> Bool {
        guard ready, violation == nil, let pending = state.pending else { return false }
        return pending.candidates.contains { $0.state == .active && $0.attempt == attempt }
    }

    /// The first to connect wins: its link is made, and the other radio connects end. Every layer call
    /// comes first, and the stream and the attempt are checked after each, because a seam fault in one
    /// of them resets the controller; only then is the state changed. No handle is returned for a link
    /// that is not there.
    private func publishWinner(_ attempt: HciConnectAttempt) -> UInt16? {
        guard isActive(attempt), let pending = state.pending,
            let winner = pending.candidates.first(where: { $0.state == .active && $0.attempt == attempt })
        else { return nil }
        let address = winner.address
        // No fifth link: an attempt is only made below the limit, so this is not reached with a live attempt.
        guard state.links.count < BluetoothLimits.links, let handle = allocateHandle() else { return nil }
        cancelAttempts(except: attempt)
        guard isActive(attempt) else { return nil }
        endWanted()
        guard isActive(attempt) else { return nil }
        state.pending = nil
        state.links[handle] = HciLinkState(address: address)
        counters.linksOpened += 1
        emit(
            HciEvents.leConnectionComplete(
                status: 0, handle: handle, peer: address, interval: pending.interval, latency: pending.latency,
                timeout: pending.timeout))
        // A completion that did not fit closed the stream, and the reset removed the link.
        return violation == nil ? handle : nil
    }

    /// The radio failed an attempt. The candidate is asked again after the
    /// delays of `connectRetryDelays`, and its failure after the last ends the
    /// procedure with 0x3E naming it; its slot passes to the next candidate.
    public func linkConnectFailed(_ attempt: HciConnectAttempt) {
        if deferIfReentrant({ [self] in linkConnectFailed(attempt) }) { return }
        enterCall()
        defer { leaveCall() }
        guard ready, violation == nil,
            let index = state.pending?.candidates.firstIndex(where: { $0.state == .active && $0.attempt == attempt })
        else { return }
        let address = state.pending?.candidates[index].address ?? HciAddress(type: 0, bytes: [])
        state.pending?.candidates[index].failures += 1
        let failures = state.pending?.candidates[index].failures ?? 0
        guard failures <= BluetoothLimits.connectRetryDelays.count else {
            // Its own attempt ended with the failure: only the others are cancelled.
            setCandidate(address, .unknown)
            return finishPending(status: 0x3e, peer: address)
        }
        setCandidate(address, .waiting(clock() &+ BluetoothLimits.connectRetryDelays[failures - 1]))
        // Its slot passes to the next candidate in line.
        fillSlots()
    }

    /// Ends the pending procedure with a status, and cancels its radio connects.
    func finishPending(status code: UInt8, peer: HciAddress) {
        guard state.pending != nil else { return }
        cancelAttempts()
        guard violation == nil else { return }
        state.pending = nil
        endWanted()
        emit(HciEvents.leConnectionComplete(status: code, handle: 0, peer: peer, interval: 0, latency: 0, timeout: 0))
    }

    /// The next handle that is free: they count up from 1 and skip the ones in
    /// use, so a handle is not used again at once.
    private func allocateHandle() -> UInt16? {
        for _ in 0..<Int(BluetoothLimits.largestHandle) {
            let handle = nextHandle
            nextHandle = handle >= BluetoothLimits.largestHandle ? 1 : handle + 1
            if state.links[handle] == nil { return handle }
        }
        return nil
    }

    /// Takes a link out of the controller, with its credits and queued returns.
    func removeLink(_ handle: UInt16) -> HciLinkState? {
        guard let removed = state.links.removeValue(forKey: handle) else { return nil }
        state.creditsInUse = max(0, state.creditsInUse - removed.inUse)
        state.returnQueue.removeAll { $0.handle == handle }
        if state.returnQueue.isEmpty { state.creditDeadline = nil }
        noteEnded(handle)
        return removed
    }

    /// The handle ended, however: the guest may have packets for it in flight,
    /// which for a moment are a race, not a violation.
    func noteEnded(_ handle: UInt16) {
        let now = clock()
        recentlyEnded.removeAll { $0.handle == handle || now &- $0.endedAt >= BluetoothLimits.endedHandleGrace }
        if recentlyEnded.count >= BluetoothLimits.recentlyEndedHandles { recentlyEnded.removeFirst() }
        recentlyEnded.append((handle, now))
    }

    public func linkDisconnected(handle: UInt16, reason: UInt8) {
        if deferIfReentrant({ [self] in linkDisconnected(handle: handle, reason: reason) }) { return }
        enterCall()
        defer { leaveCall() }
        guard ready, violation == nil, removeLink(handle) != nil else { return }
        counters.linksEndedByRadio += 1
        emit(HciEvents.disconnectionComplete(handle: handle, reason: reason))
        if violation == nil { fillSlots() }
    }

    public func linkRSSI(handle: UInt16, rssi: Int8) {
        if deferIfReentrant({ [self] in linkRSSI(handle: handle, rssi: rssi) }) { return }
        state.links[handle]?.rssi = rssi
    }

    // MARK: ACL data

    func receiveACL(handleAndFlags: UInt16, data: [UInt8]) {
        let handle = handleAndFlags & 0x0fff
        let boundary = UInt8((handleAndFlags >> 12) & 3), broadcast = handleAndFlags >> 14
        guard state.links[handle] != nil else {
            // A handle that ended just now: what was in flight is dropped, not counted, and not charged.
            let now = clock()
            if recentlyEnded.contains(where: { $0.handle == handle && now >= $0.endedAt && now - $0.endedAt < BluetoothLimits.endedHandleGrace }) {
                return
            }
            counters.aclUnknownHandle += 1
            return packetNotTaken()
        }
        guard broadcast == 0, boundary != 3 else {
            counters.aclBadFlags += 1
            return packetNotTaken()
        }
        guard state.creditsInUse < BluetoothLimits.leCredits else {
            counters.aclOverCredit += 1
            return packetNotTaken()
        }
        state.creditsInUse += 1
        state.links[handle]?.inUse += 1
        let disposition = layer({ $0.sendACL(handle: handle, boundary: boundary, data: data) }) ?? .consumed
        // A close that the call caused (a seam fault) reset the links and credits: nothing is queued for them.
        guard violation == nil, state.links[handle] != nil else { return }
        switch disposition {
        case .consumed: queueCredit(handle)
        case .held: state.links[handle]?.held += 1
        }
    }

    /// A packet that is dropped and counted; more than `packetViolationsBeforeClose`
    /// in any `packetViolationWindow` of the stream end it.
    private func packetNotTaken() {
        let now = clock()
        packetDrops.append(now)
        let limit = BluetoothLimits.packetViolationsBeforeClose + 1
        if packetDrops.count > limit { packetDrops.removeFirst(packetDrops.count - limit) }
        if packetDrops.count == limit, now >= packetDrops[0], now - packetDrops[0] < BluetoothLimits.packetViolationWindow {
            violate(.packetFlood)
        }
    }

    public func linkReleaseCredit(handle: UInt16) {
        if deferIfReentrant({ [self] in linkReleaseCredit(handle: handle) }) { return }
        guard ready, violation == nil, let held = state.links[handle]?.held, held > 0 else { return }
        state.links[handle]?.held -= 1
        queueCredit(handle)
    }

    private func queueCredit(_ handle: UInt16) {
        if let index = state.returnQueue.firstIndex(where: { $0.handle == handle }) {
            state.returnQueue[index].count += 1
        } else {
            state.returnQueue.append((handle, 1))
        }
        if state.creditDeadline == nil { state.creditDeadline = clock() &+ BluetoothLimits.creditBatch }
    }

    /// Returns the queued credits in one event. The event is not maskable, and a
    /// credit is freed only once the event is queued for the guest (a close that
    /// the queueing causes resets the credits with the rest).
    func flushCredits() {
        let returned = state.returnQueue
        state.returnQueue.removeAll()
        state.creditDeadline = nil
        guard !returned.isEmpty else { return }
        emit(HciEvents.numberOfCompletedPackets(returned.map { ($0.handle, $0.count) }))
        guard violation == nil else { return }
        for entry in returned {
            if let inUse = state.links[entry.handle]?.inUse { state.links[entry.handle]?.inUse = max(0, inUse - entry.count) }
            state.creditsInUse = max(0, state.creditsInUse - entry.count)
        }
    }

    /// An L2CAP PDU for the guest: ACL packets of at most `aclData` bytes, the
    /// first with the start flag and the rest as continuations. False, and not
    /// taken, when the output and the whole PDU as it goes on the stream would be
    /// more than `outboundForLayer`: the layer is told when it falls to
    /// `outboundRoom`. False too from inside a layer call (the layer is told when
    /// the drain ends).
    @discardableResult
    public func linkACL(handle: UInt16, pdu: [UInt8]) -> Bool {
        // From inside a layer call a PDU is not taken, whatever the output holds, and nothing of it is
        // kept (so it is not one of the calls that wait for the drain): the layer keeps it, and is told
        // once, when the entry point's drain ends, that it may offer it again.
        if layerDepth > 0 {
            noteReentry()
            if notifyingRoom { roomOwedLater = true } else { roomOwed = true }
            return false
        }
        enterCall()
        defer { leaveCall() }
        guard ready, violation == nil, state.links[handle] != nil, !pdu.isEmpty else { return true }
        // The PDU is taken whole or not at all: its frames, with their headers, must fit in what is left of
        // the 128 KiB, so the mandatory events always keep the rest.
        let frames = (pdu.count + BluetoothLimits.aclData - 1) / BluetoothLimits.aclData
        guard outputByteCount + pdu.count + frames * BluetoothLimits.aclFrameHeader <= BluetoothLimits.outboundForLayer else {
            owesRoom = true
            counters.aclRefused += 1
            return false
        }
        var offset = 0
        while offset < pdu.count {
            let end = min(pdu.count, offset + BluetoothLimits.aclData)
            let flags: UInt16 = offset == 0 ? 0x2000 : 0x1000
            enqueue(
                BluetoothWire.encode(.acl(handleAndFlags: handle | flags, data: Array(pdu[offset..<end]))), droppable: false)
            if violation != nil { return true }
            offset = end
        }
        return true
    }
}
