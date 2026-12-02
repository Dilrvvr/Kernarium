// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Security

/// The LE controller the Android guest talks to over the Bluetooth stream
/// (`BluetoothWire`): it answers every HCI command the stack sends at once and
/// never waits for the radio, keeps the controller's state (event masks, scan,
/// accept list, links, credits), and turns the layer below it (`HciLinkLayer`:
/// the radio, ATT and L2CAP, which another part builds) into advertising
/// reports, connection events and ACL data.
///
/// It is a state machine with no queue, timer or socket of its own, so it is not
/// `Sendable`: its owner calls every method on one serial queue. The owner
/// reads the stream into `receive`, writes `peekOutput` to the stream and
/// `consumeOutput`s what was written, and calls `tick` when `nextDeadline`
/// passes (and after the clock jumps). `violation` becoming non-nil means the
/// stream must be closed.
///
/// The guest is hostile. Every bound is in `BluetoothLimits`, what breaks the
/// stream's format closes it (`BluetoothViolation`), and nothing is buffered
/// without a bound. The controller never logs an address, a name or a value.
public final class HciController: HciLinkEvents {
    /// The HCI and LMP version it reports: Bluetooth 5.0.
    public static let version: UInt8 = 0x09
    /// The company it reports: the specification's "not assigned" value.
    public static let company: UInt16 = 0xffff

    /// LMP features page 0: LE Supported (Controller), bit 38, and Secure Simple
    /// Pairing (Controller Support), bit 51. The stack asserts the second at
    /// every start, whatever the controller does with pairing.
    static let lmpFeatures: UInt64 = 1 << 38 | 1 << 51
    static let leFeatures: UInt64 = 0x01
    static let leStates: UInt64 = 0x0000_03ff_ffff_ffff
    static let bredrBufferLength: UInt16 = 1021
    static let bredrBuffers: UInt16 = 4
    static let secureSimplePairingBit: UInt64 = 1 << 0
    static let leHostBit: UInt64 = 1 << 1
    static let simultaneousHostBit: UInt64 = 1 << 2
    static let secureConnectionsHostBit: UInt64 = 1 << 3

    let address: HciAddress
    public var link: (any HciLinkLayer)?
    let clock: () -> UInt64
    let random: (Int) -> [UInt8]
    let log: (String) -> Void

    public internal(set) var counters = BluetoothCounters()
    /// Set when the stream must be closed: it breaks the format or the bounds.
    public internal(set) var violation: BluetoothViolation?
    /// The owner's end of a close: called once for each violation, when the call
    /// that raised it has returned (whoever made the call: the guest's bytes, the
    /// timer or the layer below). The stream must be closed.
    public var onClose: ((BluetoothViolation) -> Void)?
    /// Depth of the controller's own entry points on the stack, and whether a
    /// close waits for the outermost one to return.
    private var callDepth = 0
    private var closePending = false

    var streamOpen = false
    var ready = false
    var reader = BluetoothGuestFrameReader()
    /// Frames decoded from the guest's bytes, in all (what a test reads to see
    /// how much of a large receive was decoded).
    var framesDecoded = 0
    var helloDeadline: UInt64?
    var output: [UInt8] = []
    var outputHead = 0
    var state = HciControllerState()
    /// Peers the guest disconnected, and when they may be connected again.
    var heldOff: [(address: HciAddress, until: UInt64)] = []
    /// Until when a peer without an entry in `heldOff` is held off, because an
    /// entry that had not expired was evicted for room.
    var holdOffFloor: UInt64 = 0
    /// Handles that ended within `endedHandleGrace`, newest last.
    var recentlyEnded: [(handle: UInt16, endedAt: UInt64)] = []
    /// When the packets that could not be taken arrived: the last 65 of this stream.
    var packetDrops: [UInt64] = []
    /// When the stream opened and ended, whether its hello was read, and how
    /// many streams in a row did not last (`reconnectDelay`).
    var streamOpenedAt: UInt64 = 0
    var streamEndedAt: UInt64?
    var streamHelloRead = false
    var streamsNotLasting = 0
    /// When each address was last heard, kept for the stream and across a Reset.
    var sightings = HciSightings()
    /// The next radio attempt: rises through the run and survives a Reset, so
    /// no attempt is used twice and an answer from before a Reset is not mistaken
    /// for a live one. Past `UInt32.max` there is none: the stream is closed
    /// (a seam fault) rather than a number reused.
    var nextAttempt: UInt64 = 1
    /// Layer calls on the stack, calls from the layer made inside them that wait
    /// to run (`drainDeferred`), how many were kept since the queue was last
    /// empty (the bound counts them all, those kept while it runs included), and
    /// whether the queue is running.
    var layerDepth = 0
    var deferredCalls: [() -> Void] = []
    var deferredCount = 0
    var drainingDeferred = false
    /// A PDU was offered from inside a layer call and refused, which keeps nothing
    /// of it: the layer is told once that it may offer again, when the drain of
    /// an entry point ends (`roomOwed`); an offer made from inside that very
    /// notification is told at the next entry point's (`roomOwedLater`).
    var roomOwed = false
    var roomOwedLater = false
    /// Whether a notification of room is a layer call on the stack.
    var notifyingRoom = false
    /// The layer's data was refused: it is told when the output has room again.
    var owesRoom = false
    /// Whether a call of the layer from inside its own call asserts in a Debug
    /// build; the tests that misuse the seam on purpose clear it.
    public var assertsOnReentry = true
    /// The reports given in the last second. It is the controller's, not the
    /// state Reset restores, so a Reset or an open does not renew the budget.
    var rate = HciReportRate()
    var nextHandle: UInt16 = 1

    /// `address` is the controller's own, from the guest's identity. `clock` is
    /// a monotonic time in nanoseconds; `random` gives that many random bytes
    /// (it defaults to the system's).
    public init(
        address: HciAddress, link: (any HciLinkLayer)? = nil, clock: @escaping () -> UInt64,
        random: @escaping (Int) -> [UInt8] = HciController.systemRandom, log: @escaping (String) -> Void = { _ in }
    ) {
        self.address = HciAddress(type: 0, bytes: address.bytes)
        self.link = link
        self.clock = clock
        self.random = random
        self.log = log
    }

    /// The system's random bytes (`SecRandomCopyBytes`, and the system
    /// generator should that fail).
    public static func systemRandom(_ count: Int) -> [UInt8] {
        var bytes = [UInt8](repeating: 0, count: count)
        if SecRandomCopyBytes(kSecRandomDefault, count, &bytes) != errSecSuccess {
            var generator = SystemRandomNumberGenerator()
            for index in bytes.indices { bytes[index] = UInt8.random(in: 0...255, using: &generator) }
        }
        return bytes
    }

    // MARK: The layer below

    /// A call of the layer below. While it is on the stack, calls from the layer
    /// are not run but kept (`deferIfReentrant`), and run in order once the
    /// controller's own work has returned: after each frame of the guest's bytes
    /// it served, and when any other entry point returns. The operation that
    /// asked is finished then, so it never finds its state changed under it.
    @discardableResult
    func layer<T>(_ call: (any HciLinkLayer) -> T) -> T? {
        guard let link else { return nil }
        layerDepth += 1
        defer { layerDepth -= 1 }
        return call(link)
    }

    /// Runs the kept calls in order, those they keep in turn included, until
    /// none is left or the stream is closed. At the end of an entry point
    /// (`deliverRoom`) the layer is told once that it may offer again, if it
    /// offered a PDU from inside one of its calls (which was refused); an offer
    /// it makes from inside that notification is owed to the next entry point,
    /// which nothing but the guest's bytes, the owner's reading and timer or the
    /// layer's own calls begin, so a layer that always offers is told once for
    /// each of them and never in a loop.
    func drainDeferred(deliverRoom: Bool = true) {
        guard !drainingDeferred, layerDepth == 0 else { return }
        drainingDeferred = true
        defer { drainingDeferred = false }
        var told = false
        while violation == nil {
            if !deferredCalls.isEmpty {
                let next = deferredCalls.removeFirst()
                next()
            } else if deliverRoom, roomOwed, !told {
                told = true
                notifyRoom()
            } else {
                break
            }
        }
        guard violation == nil else { return discardDeferred() }
        deferredCalls.removeAll()
        deferredCount = 0
        if deliverRoom, roomOwedLater {
            roomOwedLater = false
            roomOwed = true
        }
    }

    /// Tells the layer that it may offer what it kept. The notification is owed
    /// no more once it is made.
    func notifyRoom() {
        roomOwed = false
        notifyingRoom = true
        defer { notifyingRoom = false }
        layer { $0.outputRoom() }
    }

    /// Drops what is kept: nothing queued outlives the stream that raised it,
    /// and the count of one drain does not carry into the next.
    func discardDeferred() {
        deferredCalls.removeAll()
        deferredCount = 0
        roomOwed = false
        roomOwedLater = false
    }

    /// True when a call from the layer arrived inside a layer call: it is
    /// counted, asserted and kept to run afterwards, and `call` is that run.
    func deferIfReentrant(_ call: @escaping () -> Void) -> Bool {
        guard layerDepth > 0 else { return false }
        if countReentry() { deferredCalls.append(call) }
        return true
    }

    /// Counts a call made from inside a layer call against the bound of one
    /// drain: more than `deferredLayerCalls` is a seam fault, and false.
    func countReentry() -> Bool {
        noteReentry()
        guard deferredCount < BluetoothLimits.deferredLayerCalls else {
            violate(.seamFault)
            return false
        }
        deferredCount += 1
        return true
    }

    /// A call from the layer made inside a layer call, which the contract forbids.
    func noteReentry() {
        counters.layerReentries += 1
        #if DEBUG
        if assertsOnReentry { assertionFailure("HciLinkEvents call from inside an HciLinkLayer call") }
        #endif
    }

    // MARK: The stream

    /// A stream to the guest was opened: the hello goes first. The controller
    /// starts as it does after a power-on, and is ready when the guest says open.
    /// The open is an entry point: a close that the layer's reset causes (a seam
    /// fault) stands, and the owner hears of it when the open is complete.
    public func streamOpened() {
        enterCall()
        defer { leaveCall() }
        discardDeferred()
        violation = nil
        closePending = false
        streamOpenedAt = clock()
        streamEndedAt = nil
        streamHelloRead = false
        ready = false
        streamOpen = true
        counters.streamOpens += 1
        resetController()
        // What the layer said from inside its reset is about the state the reset dropped.
        discardDeferred()
        reader.reset()
        output.removeAll()
        outputHead = 0
        owesRoom = false
        sightings.removeAll()
        recentlyEnded.removeAll()
        packetDrops.removeAll()
        guard violation == nil else { return }
        output.append(contentsOf: BluetoothWire.hello)
        helloDeadline = clock() &+ BluetoothLimits.helloTimeout
    }

    /// The stream ended, whoever ended it: the links, scan and connects go.
    public func streamClosed() {
        guard streamOpen else { return }
        enterCall()
        defer { leaveCall() }
        if violation == nil { counters.otherCloses += 1 }
        let upFor = (streamEndedAt ?? clock()) &- streamOpenedAt
        streamsNotLasting = streamHelloRead && upFor >= BluetoothLimits.streamStable ? 0 : streamsNotLasting + 1
        streamOpen = false
        ready = false
        resetController()
        // Nothing the layer said from inside its reset outlives the stream, or holds the controller.
        discardDeferred()
        sightings.removeAll()
        recentlyEnded.removeAll()
        packetDrops.removeAll()
        output.removeAll()
        outputHead = 0
        owesRoom = false
        reader.reset()
        helloDeadline = nil
    }

    /// Whether the stream may be opened again in this run: not after the third
    /// close for a violation.
    public var reconnectAllowed: Bool {
        counters.totalViolationCloses < BluetoothLimits.violationClosesPerRun
    }

    /// How long the owner waits before it opens the stream again: 0.5, 1, 2, 4
    /// and 8 seconds for streams that did not last in a row, and 0.5 again once
    /// a stream has passed its hello and stayed up a minute.
    public var reconnectDelay: Double { BluetoothLimits.reconnectDelay(afterFailures: streamsNotLasting) }

    /// Bytes the guest sent. Bytes after a violation are ignored. A hello that
    /// is not complete by its deadline is late, whether or not the timer has
    /// run: the owner may read a stream before it services the timer.
    public func receive(_ bytes: some Collection<UInt8>) {
        enterCall()
        defer { leaveCall() }
        guard streamOpen, violation == nil else { return }
        if let deadline = helloDeadline, !reader.helloReceived, clock() >= deadline { return violate(.helloTimeout) }
        // A slice at a time: what a slice decodes to is served before the next is read, so no call, however
        // large, holds more than a slice's frames.
        var index = bytes.startIndex
        while index != bytes.endIndex {
            let end = bytes.index(index, offsetBy: BluetoothLimits.streamReadBuffer, limitedBy: bytes.endIndex) ?? bytes.endIndex
            let result = reader.feed(bytes[index..<end])
            index = end
            framesDecoded += result.frames.count
            if result.helloRead {
                helloDeadline = nil
                streamHelloRead = true
            }
            for frame in result.frames {
                dispatch(frame)
                // What the layer answered inside the frame's calls is served before the next frame is.
                drainDeferred(deliverRoom: false)
                if violation != nil { return }
            }
            if let failure = result.failure { return violate(failure.violation) }
        }
    }

    /// Bytes waiting for the guest.
    public var outputByteCount: Int { output.count - outputHead }

    /// Up to `maxBytes` of what is waiting for the guest, not removed.
    public func peekOutput(maxBytes: Int) -> [UInt8] {
        Array(output[outputHead..<outputHead + min(max(maxBytes, 0), outputByteCount)])
    }

    /// Removes the first `count` bytes of the output: the stream took them.
    public func consumeOutput(_ count: Int) {
        enterCall()
        defer { leaveCall() }
        outputHead += min(max(count, 0), outputByteCount)
        if outputHead == output.count {
            output.removeAll(keepingCapacity: true)
            outputHead = 0
        } else if outputHead >= 64 * 1024 {
            output.removeFirst(outputHead)
            outputHead = 0
        }
        if owesRoom, outputByteCount <= BluetoothLimits.outboundRoom {
            owesRoom = false
            notifyRoom()
        }
    }

    func dispatch(_ frame: BluetoothGuestFrame) {
        switch frame {
        case .control(.open, _):
            resetController()
            ready = true
            enqueue(BluetoothWire.encode(.control(.ready, body: [])), droppable: false)
        case .control(.closed, _):
            ready = false
            resetController()
        case .control:
            violate(.unknownControl)
        case .command(let opcode, let parameters):
            guard ready else { return violate(.commandBeforeReady) }
            execute(opcode: opcode, parameters: parameters)
        case .acl(let handleAndFlags, let data):
            guard ready else { return violate(.aclBeforeReady) }
            receiveACL(handleAndFlags: handleAndFlags, data: data)
        }
    }

    /// An entry point of the controller begins, and ends: the owner hears of a
    /// close when the outermost one returns, with the controller consistent.
    func enterCall() { callDepth += 1 }

    func leaveCall() {
        // The kept calls run while the entry point is still open, so a close they cause, or one that
        // happens inside a layer call they make, is told below and never from inside that call.
        if callDepth == 1 { drainDeferred() }
        callDepth -= 1
        guard callDepth == 0 else { return }
        guard closePending, let reason = violation else { return }
        closePending = false
        onClose?(reason)
    }

    /// Ends the stream's use. Every close of the controller's making is here.
    func violate(_ reason: BluetoothViolation) {
        guard streamOpen, violation == nil else { return }
        violation = reason
        closePending = true
        if streamEndedAt == nil { streamEndedAt = clock() }
        counters.violationCloses[reason, default: 0] += 1
        log("bluetooth: stream closed, \(reason.rawValue)")
        ready = false
        resetController()
        // The close is final: nothing the layer said from inside the reset survives it.
        discardDeferred()
        output.removeAll()
        outputHead = 0
        owesRoom = false
        reader.reset()
        helloDeadline = nil
        // Not inside an entry point: nothing will return to report it.
        if callDepth == 0 { enterCall(); leaveCall() }
    }

    // MARK: Output

    func enqueue(_ bytes: [UInt8], droppable: Bool) {
        guard streamOpen, violation == nil else { return }
        guard outputByteCount + bytes.count <= BluetoothLimits.outbound else {
            if droppable {
                counters.framesDroppedByOutput += 1
            } else {
                violate(.outboundOverflow)
            }
            return
        }
        output.append(contentsOf: bytes)
    }

    /// Sends an event if the guest's event masks allow it.
    func emit(_ event: HciEvent) {
        switch event.code {
        case HciEventCode.commandComplete, HciEventCode.commandStatus, HciEventCode.numberOfCompletedPackets:
            break
        case HciEventCode.leMeta:
            guard let subevent = event.parameters.first, state.mask.allows(leSubevent: subevent) else { return }
        default:
            guard state.mask.allows(event.code) else { return }
        }
        enqueue(BluetoothWire.encode(.event(code: event.code, parameters: event.parameters)), droppable: false)
    }

    // MARK: Time

    /// The time `tick` next has work, or nil.
    public var nextDeadline: UInt64? {
        var deadlines: [UInt64] = []
        if let helloDeadline { deadlines.append(helloDeadline) }
        if let credit = state.creditDeadline { deadlines.append(credit) }
        if let inquiry = state.inquiryDeadline { deadlines.append(inquiry) }
        if let scan = state.scanStartDeadline { deadlines.append(scan) }
        if let pending = state.pending {
            for candidate in pending.candidates {
                if case .waiting(let until) = candidate.state { deadlines.append(until) }
            }
            if let recheck = pending.recheck { deadlines.append(recheck) }
        }
        return deadlines.min()
    }

    /// Does what is due: the hello's deadline, returned credits, the end of an
    /// inquiry, a postponed scan start and connects held off.
    public func tick() {
        enterCall()
        defer { leaveCall() }
        guard streamOpen, violation == nil else { return }
        let now = clock()
        if let helloDeadline, now >= helloDeadline, !reader.helloReceived { return violate(.helloTimeout) }
        if let credit = state.creditDeadline, now >= credit { flushCredits() }
        if let inquiry = state.inquiryDeadline, now >= inquiry {
            state.inquiryDeadline = nil
            emit(HciEvents.inquiryComplete(status: 0))
        }
        applyScan()
        startDuePending(now: now)
    }

    // MARK: Memory

    /// What the controller holds, counted by its own accounting: the output,
    /// the reader's partial frame, and each table by its entries. The bounds
    /// keep it under `BluetoothLimits.memoryCeiling`.
    public var memoryUse: Int {
        let table = 64  // a table entry: an address or key and its bookkeeping
        return output.count + reader.pendingByteCount + 4096
            + state.duplicates.count * table + rate.perPeer.count * table
            + state.acceptList.count * table + sightings.count * table + heldOff.count * table
            + state.links.count * 256 + state.returnQueue.count * table
            + (state.pending?.candidates.count ?? 0) * table
    }
}

/// What the controller's Reset restores.
struct HciControllerState {
    var mask = HciEventMask()
    var hostFeatures: UInt64 = 0
    var localName = [UInt8](repeating: 0, count: 248)
    var classOfDevice: [UInt8] = [0, 0, 0]
    var pageTimeout: UInt16 = 0x2000
    var scanEnable: UInt8 = 0
    var randomAddress: [UInt8]?
    var advertisingEnabled = false
    var advertisingData: [UInt8] = []
    var scanResponseData: [UInt8] = []

    var scanEnabled = false
    var scanActive = false
    var scanFilterPolicy: UInt8 = 0
    var filterDuplicates = false
    var duplicates = HciDuplicateFilter()
    /// Whether the radio is told to scan, and when it was last told to start
    /// (kept across a Reset: the limit is the radio's).
    var radioScanning = false
    var lastScanStart: UInt64?
    var scanStartDeadline: UInt64?

    var acceptList: [HciAddress] = []
    var pending: HciPendingConnection?
    /// The addresses the layer was told the open procedure wants.
    var wanted: [HciAddress] = []
    var links: [UInt16: HciLinkState] = [:]
    var inquiryDeadline: UInt64?

    var creditsInUse = 0
    var returnQueue: [(handle: UInt16, count: Int)] = []
    var creditDeadline: UInt64?
}

struct HciLinkState {
    var address: HciAddress
    var rssi: Int8 = 127
    var lastRSSIRead: UInt64?
    /// ACL packets of the guest not yet returned (queued returns included).
    var inUse = 0
    /// Of those, packets the layer below holds.
    var held = 0
}

struct HciPendingConnection {
    enum State: Equatable {
        /// Queued for a slot (the links or the radio connects are at their
        /// limit), or its wait is over; `fillSlots` asks it in its turn.
        case untried
        /// Asked, and the layer does not know the peer.
        case unknown
        /// Waits until the time: the guest just disconnected the peer, or the
        /// radio's connect failed and is asked again then.
        case waiting(UInt64)
        case active
    }

    struct Candidate {
        var address: HciAddress
        var state: State
        /// The radio connect asked of the layer: set while the candidate is active.
        var attempt: HciConnectAttempt?
        /// Failures of the radio's connects to it in this procedure.
        var failures: Int
        /// When it began to wait for a slot (a retry: when its wait was due), which
        /// orders the retries that wait: the earliest due is asked first.
        var dueSince: UInt64 = 0
    }

    var policy: UInt8
    var interval: UInt16
    var latency: UInt16
    var timeout: UInt16
    var candidates: [Candidate]
    /// A retry that is due and finds no slot always leaves a wake: when the
    /// procedure looks at it again (every `connectRetryDelays[0]`, until it has a slot).
    var recheck: UInt64?
}

/// The addresses already reported in one scan (an advertisement and its scan
/// response are one): the first `duplicateFilter` of them, the oldest forgotten.
struct HciDuplicateFilter {
    typealias Key = HciAddress

    private var keys = Set<Key>()
    private var order: [Key] = []
    private var head = 0

    var count: Int { keys.count }

    func contains(_ key: Key) -> Bool { keys.contains(key) }

    mutating func insert(_ key: Key) {
        guard keys.insert(key).inserted else { return }
        order.append(key)
        if keys.count > BluetoothLimits.duplicateFilter {
            keys.remove(order[head])
            head += 1
            if head >= BluetoothLimits.duplicateFilter {
                order.removeFirst(head)
                head = 0
            }
        }
    }

    mutating func removeAll() {
        keys.removeAll()
        order.removeAll()
        head = 0
    }
}

/// The reports given in the last second, in all and for each peer: a trailing
/// window, so no second of time has more than `reportsPerSecond` reports or
/// `reportsPerPeerPerSecond` of one peer. It holds at most `reportsPerSecond`
/// entries.
struct HciReportRate {
    private var admitted: [(time: UInt64, address: HciAddress)] = []
    private(set) var perPeer: [HciAddress: Int] = [:]

    /// Admits `count` reports of one peer together, or none.
    mutating func admit(_ address: HciAddress, now: UInt64, count: Int = 1) -> Bool {
        var expired = 0
        while expired < admitted.count {
            let time = admitted[expired].time
            // A time ahead of the clock is not in the past second: it goes too.
            if time <= now, now - time < BluetoothLimits.nanosecondsPerSecond { break }
            let peer = admitted[expired].address
            if let count = perPeer[peer], count > 1 { perPeer[peer] = count - 1 } else { perPeer[peer] = nil }
            expired += 1
        }
        if expired > 0 { admitted.removeFirst(expired) }
        guard admitted.count + count <= BluetoothLimits.reportsPerSecond,
            perPeer[address, default: 0] + count <= BluetoothLimits.reportsPerPeerPerSecond
        else { return false }
        for _ in 0..<count { admitted.append((now, address)) }
        perPeer[address, default: 0] += count
        return true
    }
}

/// When each address was last heard, as a number that rises with every
/// sighting: at most `heardAddresses` of them, the least recently heard evicted.
struct HciSightings {
    private var heard: [HciAddress: UInt64] = [:]
    private var sequence: UInt64 = 0

    var count: Int { heard.count }

    /// The address's order of hearing (higher is later), or nil when it is not
    /// remembered.
    func rank(_ address: HciAddress) -> UInt64? { heard[address] }

    mutating func note(_ address: HciAddress) {
        sequence &+= 1
        heard[address] = sequence
        if heard.count > BluetoothLimits.heardAddresses,
            let oldest = heard.min(by: { $0.value < $1.value })?.key
        {
            heard[oldest] = nil
        }
    }

    mutating func removeAll() {
        heard.removeAll()
        sequence = 0
    }
}
