// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

final class RigClock {
    var now: UInt64 = 10 * BluetoothLimits.nanosecondsPerSecond
}

final class RigPosts {
    var items: [() -> Void] = []
}

/// The real controller with the real bridge below it and a scripted radio under that, and the guest's end
/// of the stream: what the guest's stack would send, and what it would receive.
final class BridgeRig {
    let clock = RigClock()
    let posts = RigPosts()
    let radio: ScriptedRadio
    /// The radio gate between the bridge and the radio, in a rig made with `gated`.
    let gate: BluetoothRadioGate?
    let bridge: BluetoothBridge
    let controller: HciController
    static let salt = [UInt8](repeating: 0x5a, count: 32)
    static let localAddress = HciAddress(type: 0, bytes: [0x01, 0x00, 0x00, 0x00, 0x00, 0x02])

    /// The closes the controller reported to its owner.
    var closes: [BluetoothViolation] = []
    /// Whether the rig reads what the controller has for the guest (a guest that does not read).
    var readOutput = true
    private var hostReader = BluetoothHostFrameReader()
    private(set) var events: [BluetoothEvent] = []
    private var partial: [UInt16: (channel: UInt16, length: Int, payload: [UInt8])] = [:]
    /// The L2CAP PDUs the guest received, by handle.
    private(set) var received: [UInt16: [(channel: UInt16, payload: [UInt8])]] = [:]
    private(set) var aclFrames = 0
    /// The most the controller held of ACL data for the guest at any time that the rig looked.
    private(set) var peakOutput = 0

    var now: UInt64 {
        get { clock.now }
        set { clock.now = newValue }
    }

    /// `radioPower` is what the radio reported before the guest's stream opened (the rig's radio says `on` at
    /// once); `unknown` is a radio that has not reported, and says `radioOnNeed` when the bridge says it is needed.
    init(
        open: Bool = true, radioPower: RadioPower = .on, radioOnNeed: RadioPower? = nil, gated: Bool = false,
        whileFront: ((() -> Void) -> Bool)? = nil
    ) {
        let clock = self.clock
        let posts = self.posts
        radio = ScriptedRadio(clock: { clock.now })
        radio.powerOnNeed = radioOnNeed
        let admit: (() -> Void) -> Bool = whileFront ?? { call in
            call()
            return true
        }
        gate = gated ? BluetoothRadioGate(radio: radio, clock: { clock.now }, whileFront: admit) : nil
        bridge = BluetoothBridge(
            radio: gate ?? radio, salt: BridgeRig.salt, clock: { clock.now }, post: { work in posts.items.append(work) })
        controller = HciController(
            address: BridgeRig.localAddress, link: bridge, clock: { clock.now }, random: { Array(repeating: 7, count: $0) })
        bridge.events = controller
        if let gate {
            gate.attach(bridge)
            radio.events = gate
            if radioPower != .unknown { gate.radioPower(radioPower) }
        } else {
            radio.events = bridge
            if radioPower != .unknown { bridge.radioPower(radioPower) }
        }
        controller.onClose = { [unowned self] in closes.append($0) }
        if open {
            controller.streamOpened()
            bridge.streamChanged()
            controller.receive(BluetoothWire.hello)
            send(.control(.open, body: []))
            settle()
            _ = takeEvents()
            command(0x0c01, HciEvents.le64(.max))
            command(0x2001, HciEvents.le64(.max))
        }
    }

    /// A new stream, as after the owner closed the old and connected again.
    func reopen() {
        controller.streamClosed()
        bridge.streamChanged()
        controller.streamOpened()
        bridge.streamChanged()
        hostReader = BluetoothHostFrameReader()
        partial.removeAll()
        received.removeAll()
        controller.receive(BluetoothWire.hello)
        send(.control(.open, body: []))
        settle()
        _ = takeEvents()
        command(0x0c01, HciEvents.le64(.max))
        command(0x2001, HciEvents.le64(.max))
    }

    // MARK: The guest's end

    func send(_ frame: BluetoothGuestFrame) { controller.receive(BluetoothWire.encode(guest: frame)) }

    func takeEvents() -> [BluetoothEvent] {
        defer { events.removeAll() }
        return events
    }

    /// Runs what is posted, what the radio has due and what the controller has for the guest, until nothing moves.
    func settle(rounds: Int = 400) {
        for _ in 0..<rounds {
            var moved = false
            radio.run()
            while !posts.items.isEmpty {
                moved = true
                posts.items.removeFirst()()
            }
            gate?.tick()
            controller.tick()
            bridge.tick()
            if readOutput, drain() { moved = true }
            if !moved, posts.items.isEmpty, (radio.nextDeadline.map { $0 > now } ?? true) { return }
        }
        Issue.record("the rig did not settle")
    }

    func advance(milliseconds: UInt64) {
        now += milliseconds * BluetoothLimits.nanosecondsPerMillisecond
        settle()
    }

    /// Reads what the controller has for the guest. True when there was something.
    @discardableResult
    func drain() -> Bool {
        peakOutput = max(peakOutput, controller.outputByteCount)
        var any = false
        while controller.outputByteCount > 0 {
            any = true
            let bytes = controller.peekOutput(maxBytes: 1000)
            controller.consumeOutput(bytes.count)
            for frame in hostReader.feed(bytes).frames {
                switch frame {
                case .event(let code, let parameters): events.append(BluetoothEvent(code: code, parameters: parameters))
                case .acl(let handleAndFlags, let data): receive(handleAndFlags: handleAndFlags, data: data)
                case .control: break
                }
            }
        }
        return any
    }

    /// Reassembles what the guest's stack would: PDUs by handle.
    private func receive(handleAndFlags: UInt16, data: [UInt8]) {
        aclFrames += 1
        let handle = handleAndFlags & 0x0fff
        let boundary = (handleAndFlags >> 12) & 3
        if boundary == 1 {
            guard var current = partial[handle] else { return }
            current.payload += data
            partial[handle] = current
        } else {
            guard data.count >= 4 else { return }
            partial[handle] = (
                UInt16(data[2]) | UInt16(data[3]) << 8, Int(data[0]) | Int(data[1]) << 8, Array(data[4...])
            )
        }
        if let current = partial[handle], current.payload.count >= current.length {
            partial[handle] = nil
            received[handle, default: []].append((current.channel, current.payload))
        }
    }

    /// The PDUs received on a channel of a handle since the last call.
    func take(_ handle: UInt16, channel: UInt16 = L2capChannel.att) -> [[UInt8]] {
        let all = received[handle] ?? []
        received[handle] = all.filter { $0.channel != channel }
        return all.filter { $0.channel == channel }.map(\.payload)
    }

    // MARK: Commands

    @discardableResult
    func command(_ opcode: UInt16, _ parameters: [UInt8] = []) -> [BluetoothEvent] {
        send(.command(opcode: opcode, parameters: parameters))
        settle()
        return takeEvents()
    }

    func scan(_ on: Bool, active: Bool = false, filterDuplicates: Bool = false, policy: UInt8 = 0) {
        if on { command(0x200b, [active ? 1 : 0] + HciEvents.le16(0x10) + HciEvents.le16(0x10) + [0, policy]) }
        command(0x200c, [on ? 1 : 0, filterDuplicates ? 1 : 0])
    }

    /// The address the guest sees for a radio peer.
    static func address(of key: PeerKey) -> HciAddress { PeerAddress.derive(salt: salt, key: key) }

    /// A scripted peripheral in the room, heard once so the bridge knows its key.
    @discardableResult
    func add(_ peripheral: ScriptedPeripheral, heard: Bool = true) -> ScriptedPeripheral {
        radio.add(peripheral)
        if heard {
            radio.advertise(peripheral.key)
            settle()
        }
        return peripheral
    }

    /// LE Create Connection to a peer by its address; the handle from LE Connection Complete.
    @discardableResult
    func connect(_ key: PeerKey) -> UInt16? {
        let address = BridgeRig.address(of: key)
        let result = command(0x200d, BluetoothRig.createConnection(peer: address))
        return result.compactMap(Self.connectionHandle).first
    }

    static func connectionHandle(_ event: BluetoothEvent) -> UInt16? {
        guard event.subevent == 0x01, event.parameters.count >= 12, event.parameters[1] == 0 else { return nil }
        return UInt16(event.parameters[2]) | UInt16(event.parameters[3]) << 8
    }

    /// An ACL packet for a handle: an L2CAP PDU of a channel, in fragments of at most `fragment` bytes.
    func sendPDU(_ handle: UInt16, channel: UInt16, _ payload: [UInt8], fragment: Int = 251) {
        let whole = L2capChannel.frame(channel: channel, payload: payload)
        var offset = 0
        while offset < whole.count {
            let end = min(whole.count, offset + fragment)
            let flags: UInt16 = offset == 0 ? 0x2000 : 0x1000
            send(.acl(handleAndFlags: handle | flags, data: Array(whole[offset..<end])))
            offset = end
            // A credit comes back after 10 ms.
            advance(milliseconds: 11)
        }
    }

    /// An ATT PDU for a handle, and the ATT PDUs the guest has received after it settled.
    @discardableResult
    func att(_ handle: UInt16, _ pdu: [UInt8], fragment: Int = 251) -> [[UInt8]] {
        sendPDU(handle, channel: L2capChannel.att, pdu, fragment: fragment)
        return take(handle)
    }

    /// The first ATT PDU answering `pdu`.
    func request(_ handle: UInt16, _ pdu: [UInt8]) -> [UInt8]? { att(handle, pdu).first }

    func le(_ value: UInt16) -> [UInt8] { [UInt8(value & 0xff), UInt8(value >> 8)] }

    /// The Disconnection Complete events among `events`: (handle, reason).
    static func disconnections(_ events: [BluetoothEvent]) -> [(UInt16, UInt8)] {
        events.filter { $0.code == HciEventCode.disconnectionComplete && $0.parameters.count >= 4 }.map {
            (UInt16($0.parameters[1]) | UInt16($0.parameters[2]) << 8, $0.parameters[3])
        }
    }

    /// A linked peripheral: the box, connected and with its table discovered by the guest's first request.
    struct Link {
        var key: PeerKey
        var handle: UInt16
    }

    func link(_ peripheral: ScriptedPeripheral) -> Link {
        add(peripheral)
        let handle = connect(peripheral.key)
        #expect(handle != nil)
        return Link(key: peripheral.key, handle: handle ?? 0)
    }

    /// The box's handles: service 0x0a, then a declaration and a value for each characteristic.
    enum Box {
        static let service: UInt16 = 0x0a
        static let readable: UInt16 = 0x0c  // 300 bytes
        static let writable: UInt16 = 0x0e  // read and write
        static let noResponse: UInt16 = 0x10  // write without response
        static let indicate: UInt16 = 0x12
        static let indicateCCCD: UInt16 = 0x13
        static let described: UInt16 = 0x15
        static let description: UInt16 = 0x16
        static let encrypted: UInt16 = 0x18
        static let last: UInt16 = 0x18
    }

    static func key(_ number: UInt8) -> PeerKey { PeerKey(bytes: [number, 0xaa, 0xbb, number]) }
}
