// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// The golden frames of the Bluetooth stream, which the guest's HAL and the host
/// both test against (`tests/unit/andarium/fixtures`).
enum BluetoothFixture {
    struct Frame {
        var name: String
        var bytes: [UInt8]
    }

    static func frames() throws -> [Frame] {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/bluetooth-golden-frames.txt")
        let text = try String(contentsOf: url, encoding: .utf8)
        return text.split(separator: "\n").compactMap { line -> Frame? in
            guard !line.hasPrefix("#"), let colon = line.firstIndex(of: ":") else { return nil }
            let bytes = line[line.index(after: colon)...].split(separator: " ").map { UInt8($0, radix: 16)! }
            return Frame(name: String(line[..<colon]), bytes: bytes)
        }
    }

    static func bytes(_ name: String) throws -> [UInt8] {
        guard let frame = try frames().first(where: { $0.name == name }) else { throw Missing(name: name) }
        return frame.bytes
    }

    struct Missing: Error { var name: String }
}

/// What the controller sent, decoded: an event with its parameters, as the
/// guest's stack reads it.
struct BluetoothEvent: Equatable {
    var code: UInt8
    var parameters: [UInt8]

    /// The opcode a Command Complete or Command Status answers.
    var opcode: UInt16? {
        switch code {
        case HciEventCode.commandComplete where parameters.count >= 3: UInt16(parameters[1]) | UInt16(parameters[2]) << 8
        case HciEventCode.commandStatus where parameters.count >= 4: UInt16(parameters[2]) | UInt16(parameters[3]) << 8
        default: nil
        }
    }

    var isComplete: Bool { code == HciEventCode.commandComplete }
    var isStatus: Bool { code == HciEventCode.commandStatus }

    /// The status of a Command Complete or Command Status.
    var status: UInt8? {
        if isComplete, parameters.count >= 4 { return parameters[3] }
        if isStatus, let first = parameters.first { return first }
        return nil
    }

    /// The return parameters of a Command Complete, status included.
    var returned: [UInt8] { isComplete ? Array(parameters.dropFirst(3)) : [] }

    var subevent: UInt8? { code == HciEventCode.leMeta ? parameters.first : nil }
}

/// A controller with a scripted layer below it, a clock the test moves, and the
/// guest's end of the stream.
final class BluetoothRig {
    var now: UInt64 = 10 * BluetoothLimits.nanosecondsPerSecond
    let link = ScriptedHciLink()
    let controller: HciController
    var logs: [String] = []
    /// The closes the controller reported to its owner.
    var closes: [BluetoothViolation] = []
    var randomBytes: [UInt8] = [1, 2, 3, 4, 5, 6, 7, 8]
    private var hostReader = BluetoothHostFrameReader()
    private(set) var acl: [(handleAndFlags: UInt16, data: [UInt8])] = []
    private(set) var controls: [BluetoothWire.ControlKind] = []

    static let localAddress = HciAddress(type: 0, bytes: [0x01, 0x00, 0x00, 0x00, 0x00, 0x02])

    /// A rig whose stream is open and whose controller is ready (the guest said
    /// open and the ready frame was read), and whose masks let every event of
    /// the controller through, as the stack sets them.
    init(open: Bool = true) {
        var rigNow: () -> UInt64 = { 0 }
        var rigRandom: (Int) -> [UInt8] = { _ in [] }
        var rigLog: (String) -> Void = { _ in }
        controller = HciController(
            address: BluetoothRig.localAddress, link: link, clock: { rigNow() }, random: { rigRandom($0) }, log: { rigLog($0) })
        rigNow = { [unowned self] in now }
        rigRandom = { [unowned self] count in Array((randomBytes + [UInt8](repeating: 0, count: count)).prefix(count)) }
        rigLog = { [unowned self] in logs.append($0) }
        link.events = controller
        controller.onClose = { [unowned self] in closes.append($0) }
        if open {
            controller.streamOpened()
            hello()
            send(.control(.open, body: []))
            _ = events()
            link.clearCalls()
        }
    }

    func hello() { controller.receive(BluetoothWire.hello) }

    /// A new stream, as after the owner closed the old and connected again:
    /// the hello is exchanged and the guest says open, if `ready`.
    func reopen(ready: Bool = true) {
        controller.streamClosed()
        controller.streamOpened()
        hostReader = BluetoothHostFrameReader()
        if ready {
            hello()
            send(.control(.open, body: []))
        }
        _ = events()
        link.clearCalls()
    }

    func send(_ frame: BluetoothGuestFrame) { controller.receive(BluetoothWire.encode(guest: frame)) }

    func advance(milliseconds: UInt64) {
        now += milliseconds * BluetoothLimits.nanosecondsPerMillisecond
        controller.tick()
    }

    /// The frames the controller has for the guest, taken out. ACL data and
    /// control frames are kept for `acl` and `controls`.
    func frames() -> [BluetoothHostFrame] {
        var all: [BluetoothHostFrame] = []
        while controller.outputByteCount > 0 {
            let bytes = controller.peekOutput(maxBytes: 1000)
            controller.consumeOutput(bytes.count)
            all += hostReader.feed(bytes).frames
        }
        return all
    }

    /// What the controller asked of the layer, but for the wanted addresses.
    var layerCalls: [ScriptedHciLink.Call] {
        link.calls.filter {
            if case .setWanted = $0 { return false }
            return true
        }
    }

    /// The events among the frames the controller has for the guest.
    func events() -> [BluetoothEvent] {
        var events: [BluetoothEvent] = []
        for frame in frames() {
            switch frame {
            case .event(let code, let parameters): events.append(BluetoothEvent(code: code, parameters: parameters))
            case .acl(let handleAndFlags, let data): acl.append((handleAndFlags, data))
            case .control(let kind, _): controls.append(kind)
            }
        }
        return events
    }

    /// Sends a command and returns the events it caused.
    @discardableResult
    func command(_ opcode: UInt16, _ parameters: [UInt8] = []) -> [BluetoothEvent] {
        send(.command(opcode: opcode, parameters: parameters))
        return events()
    }

    /// The Command Complete or Command Status answering `opcode` in the events.
    func answer(_ opcode: UInt16, _ parameters: [UInt8] = []) -> BluetoothEvent? {
        command(opcode, parameters).first { $0.opcode == opcode }
    }

    func setMasks(primary: UInt64 = .max, le: UInt64 = .max) {
        command(0x0c01, HciEvents.le64(primary))
        command(0x2001, HciEvents.le64(le))
    }

    /// Fills the output with answers the guest has not read, until fewer than
    /// seven bytes (a Command Status) of the 256 KiB are left: the next
    /// mandatory event no longer fits.
    func fillOutput() {
        // Read Local Name (255 bytes of answer), Read Class of Device (10), Read Page Timeout (9),
        // Read Scan Enable (8) and Inquiry Cancel with nothing to cancel (7).
        let answers: [(opcode: UInt16, size: Int)] = [(0x0c14, 255), (0x0c23, 10), (0x0c17, 9), (0x0c19, 8), (0x0402, 7)]
        while BluetoothLimits.outbound - controller.outputByteCount >= 7, controller.violation == nil {
            let room = BluetoothLimits.outbound - controller.outputByteCount
            let answer = answers.first { $0.size <= room }!
            send(.command(opcode: answer.opcode, parameters: []))
        }
    }

    /// The radio connected the latest attempt for `peer`: the handle, or nil.
    @discardableResult
    func connected(_ peer: HciAddress) -> UInt16? {
        guard let attempt = link.lastAttempt(for: peer) else { return nil }
        defer { link.ended(attempt) }
        return controller.linkConnected(attempt)
    }

    /// The radio failed the latest attempt for `peer`.
    func connectFailed(_ peer: HciAddress) {
        if let attempt = link.lastAttempt(for: peer) {
            controller.linkConnectFailed(attempt)
            link.ended(attempt)
        }
    }

    /// A link, made through LE Create Connection to a known peer.
    @discardableResult
    func connect(_ peer: HciAddress, interval: UInt16 = 0x18, timeout: UInt16 = 0x1f4) -> UInt16? {
        link.knownPeers.insert(peer)
        command(0x200d, BluetoothRig.createConnection(peer: peer, interval: interval, timeout: timeout))
        guard let handle = connected(peer) else { return nil }
        _ = events()
        return handle
    }

    static func createConnection(
        peer: HciAddress, policy: UInt8 = 0, interval: UInt16 = 0x18, latency: UInt16 = 0, timeout: UInt16 = 0x1f4
    ) -> [UInt8] {
        HciEvents.le16(0x60) + HciEvents.le16(0x30) + [policy, peer.type] + peer.bytes + [0]
            + HciEvents.le16(interval) + HciEvents.le16(interval) + HciEvents.le16(latency) + HciEvents.le16(timeout)
            + HciEvents.le16(0) + HciEvents.le16(0)
    }

    static func peer(_ number: Int) -> HciAddress {
        HciAddress(type: 1, bytes: [UInt8(number & 0xff), UInt8((number >> 8) & 0xff), 0x22, 0x33, 0x44, 0xc5])
    }

    static func acceptEntry(_ address: HciAddress) -> [UInt8] { [address.type] + address.bytes }
}

/// The connectability of the stack's own LE connection manager, as far as the
/// controller meets it: it arms a background connect with LE Create Connection
/// through the accept list (the command's own peer a default address), and it
/// re-arms only after an LE Connection Complete. A failure removes the address
/// the event names from its list and, while the list is not empty, arms again;
/// a command that fails at once leaves it disarmed. A completion naming an
/// address it does not hold therefore loops without bound.
final class GdConnectModel {
    let rig: BluetoothRig
    private(set) var acceptList: [HciAddress] = []
    private(set) var armed = false
    private(set) var createCommands = 0
    private(set) var completions: [(status: UInt8, address: [UInt8])] = []
    private(set) var connected: [(handle: UInt16, address: [UInt8])] = []
    /// Commands the model may send, so a loop that never settles ends the test.
    var commandBudget = 2000

    init(_ rig: BluetoothRig) { self.rig = rig }

    /// Adds entries to the accept list, which the stack does only while disarmed, and arms once.
    func add(_ peers: [HciAddress]) {
        if armed { cancel() }
        for peer in peers {
            acceptList.append(peer)
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
        }
        arm()
    }

    private func arm() {
        guard !armed, !acceptList.isEmpty, commandBudget > 0 else { return }
        commandBudget -= 1
        createCommands += 1
        let events = rig.command(
            0x200d, BluetoothRig.createConnection(peer: HciAddress(type: 0, bytes: []), policy: 1))
        armed = events.first { $0.isStatus && $0.opcode == 0x200d }?.status == 0
        react(to: events)
    }

    /// The guest's stack reads these events.
    func react(to events: [BluetoothEvent]) {
        for event in events where event.subevent == 0x01 && event.parameters.count >= 12 {
            let status = event.parameters[1]
            let handle = UInt16(event.parameters[2]) | UInt16(event.parameters[3]) << 8
            let address = Array(event.parameters[6..<12])
            completions.append((status, address))
            armed = false
            if status == 0 {
                connected.append((handle, address))
                acceptList.removeAll { $0.bytes == address }
            } else if status != 0x02 {
                acceptList.removeAll { $0.bytes == address }
            }
            if status != 0x02 { arm() }
        }
    }

    /// Cancels the armed connect, as the stack does at its own timeout.
    func cancel() {
        let events = rig.command(0x200e)
        armed = false
        react(to: events)
    }
}

extension UInt16 {
    var lowByte: UInt8 { UInt8(self & 0xff) }
    var highByte: UInt8 { UInt8(self >> 8) }
}
