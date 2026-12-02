// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// A repeatable generator: the same seed gives the same run.
struct BluetoothFuzzGenerator: RandomNumberGenerator {
    var state: UInt64

    mutating func next() -> UInt64 {
        state = state &* 6_364_136_223_846_793_005 &+ 1_442_695_040_888_963_407
        return state ^ (state >> 29)
    }
}

/// A radio that keeps the seam's contract: it answers attempts by number and
/// holds packets as scripted. It never calls back from inside a call unless the
/// run posts actions to `inside`, which it then runs from inside its next call
/// (the layer that breaks the contract the way a real one would, by accident).
final class FuzzLink: HciLinkLayer {
    var inside: [() -> Void] = []
    private var running = false
    var insideRuns = 0

    func runInside() {
        guard !running, !inside.isEmpty else { return }
        running = true
        defer { running = false }
        let todo = inside
        inside.removeAll()
        insideRuns += todo.count
        for action in todo { action() }
    }

    weak var events: (any HciLinkEvents)?
    var knownPeers: Set<HciAddress> = []
    /// The attempts asked for known peers and not yet answered, ended or cancelled.
    var live: [HciConnectAttempt: HciAddress] = [:]
    /// Every attempt ever asked, for stale answers.
    var everAsked: [HciConnectAttempt] = []
    var held: [UInt16: Int] = [:]
    var randomHold = false
    var generator = BluetoothFuzzGenerator(state: 5)
    var roomCalls = 0

    func setScanning(_ on: Bool) { runInside() }
    func setWanted(_ addresses: [HciAddress]) { runInside() }

    func connect(_ address: HciAddress, attempt: HciConnectAttempt) -> Bool {
        everAsked.append(attempt)
        if everAsked.count > 64 { everAsked.removeFirst() }
        defer { runInside() }
        guard knownPeers.contains(address) else { return false }
        live[attempt] = address
        return true
    }

    func cancelConnect(_ attempt: HciConnectAttempt) {
        live[attempt] = nil
        runInside()
    }

    func disconnect(handle: UInt16) {
        held[handle] = nil
        runInside()
    }

    func sendACL(handle: UInt16, boundary: UInt8, data: [UInt8]) -> HciACLDisposition {
        defer { runInside() }
        if randomHold, Bool.random(using: &generator) {
            held[handle, default: 0] += 1
            return .held
        }
        return .consumed
    }

    func readRSSI(handle: UInt16) { runInside() }

    func outputRoom() {
        roomCalls += 1
        runInside()
    }

    func reset() {
        live.removeAll()
        held.removeAll()
        runInside()
    }
}

/// A separate coin, so the radio's choice does not shift the guest's sequence.
struct BluetoothFuzzCoin {
    var state: UInt64

    mutating func flip() -> Bool {
        state = state &* 2_862_933_555_777_941_757 &+ 3_037_000_493
        return (state >> 33) & 1 == 1
    }
}

/// A radio that calls the controller back from inside every call of its own,
/// whatever the contract says, with live, stale and invented attempts.
final class ChaosLink: HciLinkLayer {
    weak var events: (any HciLinkEvents)?
    var generator = BluetoothFuzzGenerator(state: 99)
    var depth = 0
    let peers = (0..<20).map { BluetoothRig.peer($0) }
    var attempts: [HciConnectAttempt] = []

    func chaos() {
        guard depth < 3, let events, Int.random(in: 0..<3, using: &generator) == 0 else { return }
        depth += 1
        defer { depth -= 1 }
        let peer = peers.randomElement(using: &generator)!
        let handle = UInt16.random(in: 0...12, using: &generator)
        let attempt = attempts.randomElement(using: &generator) ?? HciConnectAttempt(raw: UInt32.random(in: 1...50, using: &generator))
        switch Int.random(in: 0..<7, using: &generator) {
        case 0: _ = events.linkConnected(attempt)
        case 1: events.linkConnectFailed(attempt)
        case 2: events.linkDisconnected(handle: handle, reason: 0x13)
        case 3: _ = events.linkACL(handle: handle, pdu: [UInt8](repeating: 2, count: Int.random(in: 0...800, using: &generator)))
        case 4: events.linkReleaseCredit(handle: handle)
        case 5:
            events.linkAdvertisement(
                HciAdvertisingReport(
                    address: peer, connectable: Bool.random(using: &generator),
                    data: [UInt8](repeating: 1, count: Int.random(in: 0...40, using: &generator)), scanResponse: [1, 2]))
        default: events.linkRSSI(handle: handle, rssi: -50)
        }
    }

    func setScanning(_ on: Bool) { chaos() }
    func setWanted(_ addresses: [HciAddress]) { chaos() }

    func connect(_ address: HciAddress, attempt: HciConnectAttempt) -> Bool {
        attempts.append(attempt)
        if attempts.count > 16 { attempts.removeFirst() }
        chaos()
        return Bool.random(using: &generator)
    }

    func cancelConnect(_ attempt: HciConnectAttempt) { chaos() }
    func disconnect(handle: UInt16) { chaos() }

    func sendACL(handle: UInt16, boundary: UInt8, data: [UInt8]) -> HciACLDisposition {
        chaos()
        return Bool.random(using: &generator) ? .held : .consumed
    }

    func readRSSI(handle: UInt16) { chaos() }
    func outputRoom() { chaos() }
    func reset() { chaos() }
}

/// What a well-behaved guest and the radio do over a long run, and the
/// invariants the host must hold whatever order they come in; and a hostile
/// guest with a layer that breaks the seam's contract at every call.
struct BluetoothSeamFuzzTests {
    private struct Observer {
        var live = Set<UInt16>()
        var sent: [UInt16: Int] = [:]
        var failures: [String] = []
        var answered = 0, commands = 0, nocp = 0, connects = 0, disconnects = 0, pairs = 0
        var procedureOpen = false
        var maxOutstanding = 0

        mutating func fail(_ text: String) {
            if failures.count < 20 { failures.append(text) }
        }

        mutating func forgetLinks() {
            live.removeAll()
            sent.removeAll()
        }

        /// Reads the events the controller produced for one command (or none).
        mutating func process(_ events: [BluetoothEvent], expect opcode: UInt16?, active: Bool) {
            var pendingAnswer = opcode
            var handlesNamed = Set<UInt16>()
            var endedHere = Set<UInt16>()
            for e in events {
                switch e.code {
                case HciEventCode.commandComplete, HciEventCode.commandStatus:
                    guard let want = pendingAnswer else {
                        fail("unsolicited answer \(String(describing: e.opcode))")
                        continue
                    }
                    if e.opcode != want { fail("answer for \(String(describing: e.opcode)) expected \(want)") }
                    if let spec = HciCommandTable.byOpcode[want] {
                        switch spec.answer {
                        case .complete(let length):
                            if !e.isComplete { fail("\(String(want, radix: 16)) wanted Command Complete") }
                            if e.parameters.count != 3 + length { fail("\(String(want, radix: 16)) Complete length \(e.parameters.count)") }
                        case .status:
                            if !e.isStatus { fail("\(String(want, radix: 16)) wanted Command Status") }
                        }
                    } else if HciCommandTable.answersWithStatus(want) {
                        if !e.isStatus || e.status != 1 { fail("unknown \(String(want, radix: 16)) wanted Status 1") }
                    } else if !e.isComplete || e.parameters.count != 4 || e.status != 1 {
                        fail("unknown \(String(want, radix: 16)) wanted a Complete of status only")
                    }
                    if want == 0x0c03 {
                        forgetLinks()
                        procedureOpen = false
                    }
                    if want == 0x200d, e.isStatus, e.status == 0 { procedureOpen = true }
                    if want == 0x200e, e.isComplete, e.status == 0 { procedureOpen = true }  // its completion follows
                    pendingAnswer = nil
                    answered += 1
                case HciEventCode.numberOfCompletedPackets:
                    nocp += 1
                    let count = Int(e.parameters[0])
                    if e.parameters.count != 1 + 4 * count { fail("NOCP length") }
                    for index in 0..<count {
                        let base = 1 + 4 * index
                        let handle = UInt16(e.parameters[base]) | UInt16(e.parameters[base + 1]) << 8
                        let credits = Int(UInt16(e.parameters[base + 2]) | UInt16(e.parameters[base + 3]) << 8)
                        if !live.contains(handle) { fail("NOCP for gone handle \(handle)") }
                        if endedHere.contains(handle) { fail("NOCP after the DC of \(handle)") }
                        if sent[handle, default: 0] < credits { fail("NOCP returns \(credits) of \(sent[handle, default: 0])") }
                        sent[handle, default: 0] -= credits
                        handlesNamed.insert(handle)
                    }
                case HciEventCode.disconnectionComplete:
                    let handle = UInt16(e.parameters[1]) | UInt16(e.parameters[2]) << 8
                    if !live.contains(handle) { fail("DC for a handle that is not live \(handle)") }
                    live.remove(handle)
                    sent[handle] = nil
                    endedHere.insert(handle)
                    disconnects += 1
                case HciEventCode.leMeta where e.subevent == 0x01:
                    let status = e.parameters[1]
                    if status == 0x09 { fail("LCC 0x09") }
                    if !procedureOpen { fail("LCC with no procedure open (status \(status))") }
                    procedureOpen = false
                    if status == 0 {
                        let handle = UInt16(e.parameters[2]) | UInt16(e.parameters[3]) << 8
                        if live.contains(handle) { fail("LCC for a live handle \(handle)") }
                        live.insert(handle)
                        connects += 1
                    } else if status != 0x3e, status != 0x02 {
                        fail("LCC status \(status)")
                    }
                case HciEventCode.leMeta where e.subevent == 0x02:
                    // One or two reports; a scan response is the second, follows a scannable one, and only in an active scan.
                    let count = Int(e.parameters[1])
                    var offset = 2
                    var types: [UInt8] = []
                    for _ in 0..<count {
                        guard offset + 9 <= e.parameters.count else { fail("report length"); break }
                        types.append(e.parameters[offset])
                        offset += 9 + Int(e.parameters[offset + 8]) + 1
                    }
                    if offset != e.parameters.count { fail("report records do not fill the event") }
                    if types.contains(where: { ![0, 2, 3, 4].contains($0) }) { fail("report types \(types)") }
                    if types.count == 2 {
                        pairs += 1
                        if !active || ![0, 2].contains(types[0]) || types[1] != 4 { fail("report pair \(types)") }
                    } else if types.count == 1, types[0] == 4 || (active && [0, 2].contains(types[0])) {
                        fail("single report \(types)")
                    } else if types.count > 2 {
                        fail("report count \(types.count)")
                    }
                default: break
                }
            }
            if pendingAnswer != nil, pendingAnswer != 0x0c35 { fail("no answer for \(String(pendingAnswer!, radix: 16))") }
        }
    }

    private func le16(_ value: UInt16) -> [UInt8] { HciEvents.le16(value) }

    /// A guest that behaves as the stack's own connection manager does, against a radio that answers by the
    /// contract (`reentrant` false) or that makes about half of what it tells the controller from inside the
    /// controller's next call to it (true): the same invariants hold either way.
    @Test(arguments: [false, true], [false, true])
    func aGdLikeGuestAgainstARadioKeepsEveryInvariant(randomHold: Bool, reentrant: Bool) {
        var generator = BluetoothFuzzGenerator(state: (randomHold ? 77 : 1125) &+ (reentrant ? 1000 : 0))
        var now: UInt64 = 10 * BluetoothLimits.nanosecondsPerSecond
        let link = FuzzLink()
        link.randomHold = randomHold
        let controller = HciController(address: BluetoothRig.localAddress, link: link, clock: { now }, random: { Array(repeating: 7, count: $0) })
        link.events = controller
        controller.assertsOnReentry = !reentrant
        var hostReader = BluetoothHostFrameReader()
        var readFailures: [String] = []
        func events() -> [BluetoothEvent] {
            var out: [BluetoothEvent] = []
            while controller.outputByteCount > 0 {
                let bytes = controller.peekOutput(maxBytes: 4096)
                controller.consumeOutput(bytes.count)
                let read = hostReader.feed(bytes)
                if let failure = read.failure { readFailures.append(failure) }
                for frame in read.frames {
                    if case .event(let code, let parameters) = frame { out.append(BluetoothEvent(code: code, parameters: parameters)) }
                }
            }
            return out
        }
        var radioCoin = BluetoothFuzzCoin(state: randomHold ? 3 : 4)
        /// What the radio tells the controller: at once, or (in a re-entrant run) from inside its next call.
        func radio(_ action: @escaping () -> Void) {
            if reentrant, radioCoin.flip() { link.inside.append(action) } else { action() }
        }
        controller.streamOpened()
        controller.receive(BluetoothWire.hello)
        controller.receive(BluetoothWire.encode(guest: .control(.open, body: [])))
        _ = events()
        let peers = (0..<10).map { BluetoothRig.peer($0) }
        link.knownPeers = Set(peers.prefix(7))
        var observer = Observer()
        var active = false
        var endedAt: [UInt16: UInt64] = [:]

        func command(_ opcode: UInt16, _ parameters: [UInt8]) {
            observer.commands += 1
            controller.receive(BluetoothWire.encode(guest: .command(opcode: opcode, parameters: parameters)))
            observer.process(events(), expect: opcode, active: active)
        }
        func setMasks() {
            command(0x0c01, HciEvents.le64(0x3dbf_ffff_ffff_ffff))
            command(0x2001, HciEvents.le64(0x7f))
        }
        setMasks()
        var scanning = false
        for _ in 0..<60_000 {
            let choice = Int.random(in: 0..<100, using: &generator)
            let peer = peers.randomElement(using: &generator)!
            let anyHandle = UInt16.random(in: 1...8, using: &generator)
            let some = observer.live.randomElement(using: &generator) ?? anyHandle
            switch choice {
            case 0..<3:
                let wantActive = Bool.random(using: &generator)
                command(0x200b, [wantActive ? 1 : 0] + le16(0x60) + le16(0x30) + [1, 0])
                if !scanning { active = wantActive }
            case 3..<8:
                let enable = UInt8.random(in: 0...1, using: &generator)
                command(0x200c, [enable, UInt8.random(in: 0...1, using: &generator)])
                scanning = enable == 1
            case 8..<11: command(0x2011, [peer.type] + peer.bytes)
            case 11..<13: command(0x2012, [peer.type] + peer.bytes)
            case 13..<14: command(0x2010, [])
            case 14..<19: command(0x200d, BluetoothRig.createConnection(peer: HciAddress(type: 0, bytes: []), policy: 1))
            case 19..<22: command(0x200d, BluetoothRig.createConnection(peer: peer, policy: 0))
            case 22..<25: command(0x200e, [])
            case 25..<28: command(0x0406, le16(some) + [0x13])
            case 28..<30: command(0x2013, le16(some) + le16(6) + le16(12) + le16(0) + le16(500) + le16(0) + le16(0))
            case 30..<31: command(0x2016, le16(anyHandle))
            case 31..<32: command(0x041d, le16(anyHandle))
            case 32..<33: command(0x1405, le16(anyHandle))
            case 33..<34: command(0x0401, [0x33, 0x8b, 0x9e, UInt8.random(in: 1...12, using: &generator), 0])
            case 34..<35: command(0x0402, [])
            case 35..<36:
                if Int.random(in: 0..<20, using: &generator) == 0 {
                    command(0x0c03, [])
                    scanning = false
                    active = false
                    setMasks()
                }
            case 36..<37:
                command(UInt16.random(in: 0...0xffff, using: &generator), (0..<Int.random(in: 0...12, using: &generator)).map { _ in 0 })
            case 37..<55:
                let outstanding = observer.sent.values.reduce(0, +)
                if outstanding < BluetoothLimits.leCredits, let handle = observer.live.randomElement(using: &generator) {
                    observer.sent[handle, default: 0] += 1
                    controller.receive(
                        BluetoothWire.encode(guest: .acl(handleAndFlags: handle | 0x2000, data: [4, 0, 4, 0, 0x0a, 1, 0, 0])))
                    observer.process(events(), expect: nil, active: active)
                } else if let handle = endedAt.keys.randomElement(using: &generator), now - endedAt[handle]! < 1_500_000_000 {
                    // In flight when the link ended: a race, never a violation.
                    controller.receive(
                        BluetoothWire.encode(guest: .acl(handleAndFlags: handle | 0x2000, data: [4, 0, 4, 0, 0x0a, 1, 0, 0])))
                }
            case 55..<70:
                let report = HciAdvertisingReport(
                    address: peer, connectable: Bool.random(using: &generator), data: [2, 1, 6],
                    scanResponse: Bool.random(using: &generator) ? [2, 9, 0x41] : nil)
                radio { controller.linkAdvertisement(report) }
            case 70..<76:
                if let attempt = link.live.keys.randomElement(using: &generator) {
                    link.live[attempt] = nil
                    radio { _ = controller.linkConnected(attempt) }
                }
            case 76..<79:
                if let attempt = link.live.keys.randomElement(using: &generator) {
                    link.live[attempt] = nil
                    radio { controller.linkConnectFailed(attempt) }
                }
            case 79..<82:
                // A late answer for an attempt that is over: inert.
                if let attempt = link.everAsked.randomElement(using: &generator), link.live[attempt] == nil {
                    if Bool.random(using: &generator) {
                        radio { controller.linkConnectFailed(attempt) }
                    } else {
                        radio { _ = controller.linkConnected(attempt) }
                    }
                }
            case 82..<86:
                if let handle = controller.state.links.keys.randomElement(using: &generator) {
                    link.held[handle] = nil
                    endedAt[handle] = now
                    radio { controller.linkDisconnected(handle: handle, reason: 0x08) }
                }
            case 86..<90:
                if let handle = controller.state.links.keys.randomElement(using: &generator) {
                    let pdu = [UInt8](repeating: 1, count: Int.random(in: 1...600, using: &generator))
                    // A layer that is refused keeps the PDU (it is not offered again here).
                    radio { _ = controller.linkACL(handle: handle, pdu: pdu) }
                }
            case 90..<95:
                if let (handle, count) = link.held.first(where: { $0.value > 0 }) {
                    link.held[handle] = count - 1
                    radio { controller.linkReleaseCredit(handle: handle) }
                }
            default:
                now += UInt64.random(in: 0...300, using: &generator) * BluetoothLimits.nanosecondsPerMillisecond
                controller.tick()
            }
            // The guest ends what it saw ended: a disconnect it commanded leaves the grace too.
            for handle in observer.live where controller.state.links[handle] == nil { endedAt[handle] = now }
            observer.process(events(), expect: nil, active: active)
            observer.maxOutstanding = max(observer.maxOutstanding, observer.sent.values.reduce(0, +))
            let state = controller.state
            if state.links.count > BluetoothLimits.links { observer.fail("links \(state.links.count)") }
            if state.acceptList.count > BluetoothLimits.acceptList { observer.fail("accept list \(state.acceptList.count)") }
            if (state.pending?.candidates.filter { $0.state == .active }.count ?? 0) > BluetoothLimits.pendingConnects {
                observer.fail("more than eight attempts")
            }
            if state.duplicates.count > BluetoothLimits.duplicateFilter { observer.fail("duplicate filter") }
            if state.creditsInUse != state.links.values.map(\.inUse).reduce(0, +) { observer.fail("credits \(state.creditsInUse) differ from the links'") }
            if state.creditsInUse > BluetoothLimits.leCredits { observer.fail("more than 16 credits") }
            // A procedure with an empty accept list wants nothing, but no procedure wants something.
            if state.pending == nil, !state.wanted.isEmpty { observer.fail("the wanted set outlived the procedure") }
            if controller.memoryUse > BluetoothLimits.memoryCeiling { observer.fail("memory") }
            if let violation = controller.violation {
                observer.fail("violation \(violation)")
                break
            }
        }
        #expect(observer.failures.isEmpty, "\(observer.failures)")
        #expect(observer.answered > 5_000)
        #expect(observer.connects > 100)
        #expect(observer.nocp > (reentrant ? 50 : 100), "completed-packet events \(observer.nocp), connects \(observer.connects), answered \(observer.answered), pairs \(observer.pairs)")
        #expect(observer.pairs > 50)
        #expect(controller.counters.totalViolationCloses == 0)
        #expect(readFailures.isEmpty, "\(readFailures)")
        if reentrant {
            #expect(controller.counters.layerReentries > 1_000)
            #expect(link.insideRuns > 1_000)
        } else {
            #expect(controller.counters.layerReentries == 0)
        }
    }

    @Test func aHostileGuestWithALayerThatCallsBackFromEveryCallKeepsEveryBound() {
        var generator = BluetoothFuzzGenerator(state: 424_242)
        var now: UInt64 = 1_000_000_000
        let link = ChaosLink()
        let controller = HciController(address: BluetoothRig.localAddress, link: link, clock: { now })
        controller.assertsOnReentry = false
        link.events = controller
        var closes = 0
        controller.onClose = { _ in closes += 1 }
        var violations = 0, nocpAfterGone = 0, completionsWithoutProcedure = 0, liveHandleCompleted = 0
        var proceduresOpened = 0, completions = 0, creditEvents = 0, linksMade = 0
        var readFailures: [String] = []
        var bytesRead = 0
        let opcodes = HciCommandTable.specs.map(\.opcode)
        var hostReader = BluetoothHostFrameReader()
        var live = Set<UInt16>()
        var procedureOpen = false
        /// Takes `count` bytes (at most) of what the controller has for the guest, and reads every one of them.
        func take(_ count: Int) {
            let bytes = controller.peekOutput(maxBytes: count)
            controller.consumeOutput(bytes.count)
            bytesRead += bytes.count
            let read = hostReader.feed(bytes)
            if let failure = read.failure { readFailures.append(failure) }
            for frame in read.frames {
                // The controller's READY is the frame that says it served an open: what the guest had before is gone.
                if case .control(.ready, _) = frame {
                    live.removeAll()
                    procedureOpen = false
                    continue
                }
                guard case .event(let code, let parameters) = frame else { continue }
                if code == HciEventCode.commandStatus, parameters.count >= 4, parameters[0] == 0,
                    UInt16(parameters[2]) | UInt16(parameters[3]) << 8 == 0x200d
                {
                    procedureOpen = true
                    proceduresOpened += 1
                } else if code == HciEventCode.commandComplete, parameters.count >= 4, parameters[1] == 0x03, parameters[2] == 0x0c {
                    // A Reset ends links and procedures without an event.
                    live.removeAll()
                    procedureOpen = false
                } else if code == HciEventCode.leMeta, parameters.first == 0x01, parameters.count > 3 {
                    // One completion for each procedure, and none for a handle that is already live.
                    completions += 1
                    if !procedureOpen { completionsWithoutProcedure += 1 }
                    procedureOpen = false
                    if parameters[1] == 0 {
                        let handle = UInt16(parameters[2]) | UInt16(parameters[3]) << 8
                        linksMade += 1
                        if !live.insert(handle).inserted { liveHandleCompleted += 1 }
                    }
                } else if code == HciEventCode.disconnectionComplete, parameters.count >= 3 {
                    live.remove(UInt16(parameters[1]) | UInt16(parameters[2]) << 8)
                } else if code == HciEventCode.numberOfCompletedPackets, let handles = parameters.first {
                    creditEvents += 1
                    for index in 0..<Int(handles) where parameters.count >= 1 + 4 * (index + 1) {
                        let handle = UInt16(parameters[1 + 4 * index]) | UInt16(parameters[2 + 4 * index]) << 8
                        if !live.contains(handle) { nocpAfterGone += 1 }
                    }
                }
            }
        }
        func watch() {
            while controller.outputByteCount > 0 { take(4096) }
        }
        /// The guest's stack lets every event through, as it does after each Reset; the observer sees what it needs.
        func setMasks() {
            for (opcode, mask) in [(UInt16(0x0c01), UInt64.max), (0x2001, UInt64.max)] {
                controller.receive(BluetoothWire.encode(guest: .command(opcode: opcode, parameters: HciEvents.le64(mask))))
            }
        }
        func reopen() {
            controller.streamClosed()
            controller.streamOpened()
            hostReader = BluetoothHostFrameReader()
            live.removeAll()
            procedureOpen = false
            controller.receive(BluetoothWire.hello)
            controller.receive(BluetoothWire.encode(guest: .control(.open, body: [])))
            setMasks()
        }
        controller.streamOpened()
        controller.receive(BluetoothWire.hello)
        controller.receive(BluetoothWire.encode(guest: .control(.open, body: [])))
        setMasks()
        for step in 0..<200_000 {
            switch Int.random(in: 0..<100, using: &generator) {
            case 0..<15:
                // A well-formed command, so that procedures, links and credits happen at all.
                let peer = link.peers.randomElement(using: &generator)!
                let command: (opcode: UInt16, parameters: [UInt8])
                switch Int.random(in: 0..<6, using: &generator) {
                case 0, 1:
                    command = (0x200d, BluetoothRig.createConnection(peer: peer, policy: UInt8.random(in: 0...1, using: &generator)))
                case 2: command = (0x2011, BluetoothRig.acceptEntry(peer))
                case 3: command = (0x200e, [])
                case 4: command = (0x0406, HciEvents.le16(live.randomElement(using: &generator) ?? 1) + [0x13])
                default: command = (0x0c01, HciEvents.le64(.max))
                }
                controller.receive(BluetoothWire.encode(guest: .command(opcode: command.opcode, parameters: command.parameters)))
            case 15..<45:
                let opcode = opcodes.randomElement(using: &generator)!
                let spec = HciCommandTable.byOpcode[opcode]!
                let length = max(0, spec.minimumParameters + Int.random(in: -2...3, using: &generator))
                var parameters = (0..<min(length, 255)).map { _ in UInt8.random(in: 0...255, using: &generator) }
                if Bool.random(using: &generator), parameters.count >= 2 {
                    parameters[0] = UInt8.random(in: 0...3, using: &generator)
                    parameters[1] = 0
                }
                if opcode == 0x0c01 || opcode == 0x2001 { parameters = HciEvents.le64(.max) }
                controller.receive(BluetoothWire.encode(guest: .command(opcode: opcode, parameters: parameters)))
                if opcode == 0x0c03 { setMasks() }
            case 45..<65:
                // Mostly data for a link the guest knows, with flags that are usually valid.
                let known = Int.random(in: 0..<4, using: &generator) != 0 ? live.randomElement(using: &generator) : nil
                let flags = known != nil && Int.random(in: 0..<4, using: &generator) != 0 ? UInt16(2) : UInt16.random(in: 0...3, using: &generator)
                let handle = (known ?? UInt16.random(in: 0...12, using: &generator)) | flags << 12
                controller.receive(
                    BluetoothWire.encode(
                        guest: .acl(handleAndFlags: handle, data: [UInt8](repeating: 3, count: Int.random(in: 0...251, using: &generator)))))
            case 65..<70:
                controller.receive((0..<Int.random(in: 1...300, using: &generator)).map { _ in UInt8.random(in: 0...255, using: &generator) })
            case 70..<80:
                link.depth = 0
                link.chaos()
                link.chaos()
            case 80..<85:
                // The radio connects an attempt the controller is waiting for.
                if let attempt = controller.state.pending?.candidates.first(where: { $0.state == .active })?.attempt {
                    _ = controller.linkConnected(attempt)
                }
            case 85..<88:
                // Both end every link and procedure without an event, if the controller serves them as a
                // frame: bytes that sit in a partial frame are not one, so the observer waits to see it.
                // An open is seen as the READY frame (in `take`); a close has no frame, so what is
                // unread is read first and the close is seen as the controller no longer being ready.
                let kind: BluetoothWire.ControlKind = Bool.random(using: &generator) ? .open : .closed
                if kind == .closed { watch() }
                let wasReady = controller.ready
                controller.receive(BluetoothWire.encode(guest: .control(kind, body: [])))
                if kind == .closed, wasReady, !controller.ready, controller.violation == nil {
                    live.removeAll()
                    procedureOpen = false
                }
                if kind == .open { setMasks() }
            default:
                now += UInt64.random(in: 0...2_000_000_000, using: &generator)
                controller.tick()
            }
            // The guest reads some of what is waiting, or all: every byte it takes is read by the observer.
            if step % 3 == 0 { take(Int.random(in: 0...8000, using: &generator)) }
            watch()
            #expect(controller.outputByteCount <= BluetoothLimits.outbound)
            #expect(controller.memoryUse <= BluetoothLimits.memoryCeiling)
            let state = controller.state
            #expect(state.links.count <= BluetoothLimits.links)
            #expect(state.acceptList.count <= BluetoothLimits.acceptList)
            #expect(state.creditsInUse <= BluetoothLimits.leCredits)
            #expect(state.creditsInUse == state.links.values.map(\.inUse).reduce(0, +))
            #expect((state.pending?.candidates.filter { $0.state == .active }.count ?? 0) <= BluetoothLimits.pendingConnects)
            if controller.violation != nil {
                violations += 1
                reopen()
            }
        }
        #expect(nocpAfterGone == 0)
        #expect(completionsWithoutProcedure == 0 && liveHandleCompleted == 0)
        #expect(readFailures.isEmpty, "\(readFailures)")
        #expect(bytesRead > 1_000_000)
        #expect(
            proceduresOpened > 100 && completions > 20 && creditEvents > 10,
            "procedures \(proceduresOpened), completions \(completions), links \(linksMade), credit events \(creditEvents)")
        #expect(closes == violations)
        #expect(controller.counters.layerReentries > 1_000)
    }
}
