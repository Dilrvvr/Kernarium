// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// A radio made of what the Live radio is made of (`RadioOutbox` over `RadioAttribution`) over a Core Bluetooth the
/// test plays: the calls it makes at Core Bluetooth are recorded, and the callbacks are the test's. Its queue is a list
/// of blocks that the rig runs.
final class AttributionRadio: BluetoothRadio {
    let outbox: RadioOutbox
    /// The radio's queue: blocks posted and not yet run.
    let queue = RigPosts()
    /// The peripherals Core Bluetooth knows; a connect for another one is refused.
    var known: Set<PeerKey> = []
    /// What the radio did at Core Bluetooth, in words.
    private(set) var coreCalls: [String] = []
    private(set) var neededCount = 0
    private var states: [PeerKey: RadioPeripheralState] = [:]
    private(set) var isOn = false
    /// The connects the bridge asked for.
    private(set) var connectCalls: [PeerKey] = []

    var events: (any BluetoothRadioEvents)? {
        get { outbox.events }
        set { outbox.events = newValue }
    }

    init(clock: RigClock) {
        let queue = self.queue
        outbox = RadioOutbox(attribution: RadioAttribution(clock: { clock.now }), post: { queue.items.append($0) })
    }

    /// Runs the posted blocks, and what they post, until none is left.
    @discardableResult
    func run() -> Bool {
        var ran = false
        while !queue.items.isEmpty {
            ran = true
            queue.items.removeFirst()()
        }
        return ran
    }

    var nextDeadline: UInt64? { outbox.attribution.nextDeadline }

    func tick() {
        perform(outbox.attribution.tick())
        outbox.schedule()
    }

    // MARK: Core Bluetooth

    private func perform(_ actions: [RadioAttribution.Action]) {
        for action in actions {
            switch action {
            case .connectPeripheral(let peer):
                coreCalls.append("connect \(peer.bytes[0])")
                states[peer] = .connecting
            case .cancelPeripheralConnection(let peer):
                coreCalls.append("cancel \(peer.bytes[0])")
                states[peer] = .disconnecting
            case .startChain(let peer): coreCalls.append("chain \(peer.bytes[0])")
            case .abandonChain(let peer): coreCalls.append("abandon \(peer.bytes[0])")
            }
        }
    }

    /// Core Bluetooth's callbacks, as the test plays them.
    func didConnect(_ peer: PeerKey) {
        states[peer] = .connected
        perform(outbox.attribution.didConnect(peer))
        outbox.schedule()
    }

    func didFailToConnect(_ peer: PeerKey, _ error: RadioError = .connectionFailed) {
        states[peer] = .disconnected
        perform(outbox.attribution.didFailToConnect(peer, error))
        outbox.schedule()
    }

    func didDisconnect(_ peer: PeerKey, _ error: RadioError? = nil) {
        states[peer] = .disconnected
        perform(outbox.attribution.didDisconnect(peer, error, state: .disconnected))
        outbox.schedule()
    }

    func chainEnded(_ peer: PeerKey, _ result: Result<AttributeTree, RadioError>) {
        perform(outbox.attribution.chainEnded(peer, result))
        outbox.schedule()
    }

    func powerOn() {
        guard !isOn else { return }
        isOn = true
        outbox.attribution.powerOn()
        outbox.attribution.post(.power(.on))
        outbox.schedule()
    }

    func powerOff() {
        guard isOn else { return }
        isOn = false
        perform(outbox.attribution.powerLeftOn())
        outbox.attribution.post(.power(.off))
        outbox.schedule()
    }

    func hear(_ peer: PeerKey) {
        known.insert(peer)
        outbox.attribution.post(.advertisement(Advertisement(peer: peer)))
        outbox.schedule()
    }

    // MARK: BluetoothRadio

    func radioNeeded() {
        neededCount += 1
        powerOn()
    }

    func setScanning(_ on: Bool, allowDuplicates: Bool) {
        coreCalls.append(on ? "scan on" : "scan off")
    }

    func connect(_ peer: PeerKey, _ operation: RadioOperation) {
        connectCalls.append(peer)
        guard known.contains(peer) else {
            outbox.attribution.refuseConnect(peer, operation, .connectionFailed)
            outbox.schedule()
            return
        }
        perform(outbox.attribution.connect(peer, operation, state: states[peer] ?? .disconnected))
        outbox.schedule()
    }

    func cancelConnect(_ peer: PeerKey, _ operation: RadioOperation) {
        perform(outbox.attribution.cancelConnect(peer, operation))
        outbox.schedule()
    }

    func disconnect(_ peer: PeerKey, _ operation: RadioOperation) {
        perform(outbox.attribution.disconnect(peer, operation))
        outbox.schedule()
    }

    func discover(_ peer: PeerKey, _ operation: RadioOperation) {
        perform(outbox.attribution.discover(peer, operation))
        outbox.schedule()
    }

    func read(_ peer: PeerKey, _ attribute: AttributeID) {
        // A refusal is an event of the link, said from the queue and withdrawn with the link.
        outbox.attribution.post(.value(peer, attribute, .failure(.other)))
        outbox.schedule()
    }

    func write(_ peer: PeerKey, _ attribute: AttributeID, _ value: [UInt8], withResponse: Bool) {}
    func setNotify(_ peer: PeerKey, _ characteristic: AttributeID, _ on: Bool) {
        // The answer is an event of the link, said from the queue.
        outbox.attribution.post(.notifyState(peer, characteristic, nil))
        outbox.schedule()
    }

    /// A value the peer notified, as Core Bluetooth says it.
    func notify(_ peer: PeerKey, _ attribute: AttributeID, _ value: [UInt8]) {
        outbox.attribution.post(.value(peer, attribute, .success(value)))
        outbox.schedule()
    }
    func readRSSI(_ peer: PeerKey) {}
    func canSendWriteWithoutResponse(_ peer: PeerKey) -> Bool { true }
    func maximumWriteLength(_ peer: PeerKey, withResponse: Bool) -> Int { 20 }
}

/// The real controller, bridge and gate over an `AttributionRadio`, and the guest's end of the stream.
final class AttributionRig {
    let clock = RigClock()
    let posts = RigPosts()
    let radio: AttributionRadio
    let gate: BluetoothRadioGate
    let bridge: BluetoothBridge
    let controller: HciController
    private var hostReader = BluetoothHostFrameReader()
    private(set) var events: [BluetoothEvent] = []
    /// What the guest received, in the order the stream carried it: the events, and the ATT PDUs by handle.
    enum Received: Equatable {
        case event(BluetoothEvent)
        case att(handle: UInt16, pdu: [UInt8])
    }
    private(set) var received: [Received] = []
    /// Whether the guest reads its stream (a guest that reads late finds the output waiting).
    var guestReads = true

    init() {
        let clock = self.clock
        radio = AttributionRadio(clock: clock)
        // One queue for the radio's passes and the bridge's posted work, in the order they were posted, as the
        // session's queue has them: what the bridge posts while a pass runs runs before the pass that follows.
        let queue = radio.queue
        gate = BluetoothRadioGate(radio: radio, clock: { clock.now })
        bridge = BluetoothBridge(
            radio: gate, salt: BridgeRig.salt, clock: { clock.now }, post: { work in queue.items.append(work) })
        controller = HciController(
            address: BridgeRig.localAddress, link: bridge, clock: { clock.now }, random: { Array(repeating: 7, count: $0) })
        bridge.events = controller
        gate.attach(bridge)
        radio.events = gate
        radio.powerOn()
        settle()
        controller.streamOpened()
        bridge.streamChanged()
        controller.receive(BluetoothWire.hello)
        send(.control(.open, body: []))
        settle()
        _ = takeEvents()
        command(0x0c01, HciEvents.le64(.max))
        command(0x2001, HciEvents.le64(.max))
    }

    func send(_ frame: BluetoothGuestFrame) { controller.receive(BluetoothWire.encode(guest: frame)) }

    func takeEvents() -> [BluetoothEvent] {
        defer { events.removeAll() }
        return events
    }

    /// Runs the radio's queue, what the bridge posted and the layers' timers, until nothing moves.
    func settle(rounds: Int = 400) {
        for _ in 0..<rounds {
            var moved = radio.run()
            while !posts.items.isEmpty {
                moved = true
                posts.items.removeFirst()()
            }
            radio.tick()
            gate.tick()
            controller.tick()
            bridge.tick()
            if drain() { moved = true }
            if !moved, radio.queue.items.isEmpty, posts.items.isEmpty { return }
        }
        Issue.record("the rig did not settle")
    }

    func advance(seconds: Double) {
        clock.now += UInt64(seconds * 1000) * BluetoothLimits.nanosecondsPerMillisecond
        settle()
    }

    @discardableResult
    func drain() -> Bool {
        guard guestReads else { return false }
        var any = false
        while controller.outputByteCount > 0 {
            any = true
            let bytes = controller.peekOutput(maxBytes: 1000)
            controller.consumeOutput(bytes.count)
            for frame in hostReader.feed(bytes).frames {
                switch frame {
                case .event(let code, let parameters):
                    let event = BluetoothEvent(code: code, parameters: parameters)
                    events.append(event)
                    received.append(.event(event))
                case .acl(let handleAndFlags, let data):
                    // One fragment holds a whole ATT PDU at the default MTU.
                    guard data.count >= 4, UInt16(data[2]) | UInt16(data[3]) << 8 == L2capChannel.att else { continue }
                    received.append(.att(handle: handleAndFlags & 0x0fff, pdu: Array(data[4...])))
                default:
                    break
                }
            }
        }
        return any
    }

    /// What the guest received since the last call, in order.
    func takeReceived() -> [Received] {
        defer { received.removeAll() }
        return received
    }

    @discardableResult
    func command(_ opcode: UInt16, _ parameters: [UInt8] = []) -> [BluetoothEvent] {
        send(.command(opcode: opcode, parameters: parameters))
        settle()
        return takeEvents()
    }

    /// LE Create Connection to a peer the radio heard; the handle from LE Connection Complete, if it came.
    @discardableResult
    func connect(_ key: PeerKey) -> UInt16? {
        radio.hear(key)
        settle()
        let result = command(0x200d, BluetoothRig.createConnection(peer: BridgeRig.address(of: key)))
        if let handle = result.compactMap(BridgeRig.connectionHandle).first { return handle }
        // The connection completes when the radio says it connected.
        radio.didConnect(key)
        settle()
        return takeEventsHandle()
    }

    private func takeEventsHandle() -> UInt16? {
        let handle = events.compactMap(BridgeRig.connectionHandle).first
        events.removeAll()
        return handle
    }

    /// An ATT request on a handle, in one fragment (the first request of a link asks the bridge to discover).
    func attRequest(_ handle: UInt16, _ pdu: [UInt8]) {
        send(.acl(handleAndFlags: handle | 0x2000, data: L2capChannel.frame(channel: L2capChannel.att, payload: pdu)))
        settle()
    }

    /// The Read By Group Type request for the primary services.
    static let servicesRequest: [UInt8] = [0x10, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28]
}
