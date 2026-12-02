// SPDX-License-Identifier: GPL-2.0-or-later

// A test-only tool that runs the real Bluetooth controller and bridge against
// a TCP port, where the macOS launcher's `--vsock-forward` reaches the guest
// HAL's stream (vsock 5561). The radio under the bridge is a `ScriptedRadio`:
// empty unless `--peers` names a file of scripted peripherals, and a test can
// change that room while it runs through `--commands` (lines on standard
// input). It prints one line for each thing the guest does to the radio and,
// at the end, the counters a test judges (violations, unknown opcodes). It is
// never linked into the application.

import AndariumCore
import AndariumCoreTestSupport
import Darwin
import Foundation

private struct Options {
    var host = "127.0.0.1"
    var port: UInt16?
    var seconds = 60
    var peers: String?
    var commands = false

    init?(_ arguments: [String]) {
        var iterator = arguments.makeIterator()
        while let argument = iterator.next() {
            switch argument {
            case "--host": guard let value = iterator.next() else { return nil }; host = value
            case "--port": guard let value = iterator.next(), let port = UInt16(value) else { return nil }; self.port = port
            case "--seconds": guard let value = iterator.next(), let seconds = Int(value), seconds > 0 else { return nil }; self.seconds = seconds
            case "--peers": guard let value = iterator.next() else { return nil }; peers = value
            case "--commands": commands = true
            default: return nil
            }
        }
        guard port != nil else { return nil }
    }
}

private func say(_ line: String) {
    FileHandle.standardOutput.write(Data((line + "\n").utf8))
}

private func now() -> UInt64 { clock_gettime_nsec_np(CLOCK_UPTIME_RAW) }

/// A TCP connection to the forwarded port, or nil.
private func connectStream(host: String, port: UInt16) -> Int32? {
    let descriptor = socket(AF_INET, SOCK_STREAM, 0)
    guard descriptor >= 0 else { return nil }
    var address = sockaddr_in()
    address.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
    address.sin_family = sa_family_t(AF_INET)
    address.sin_port = port.bigEndian
    var noSignal: Int32 = 1
    setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &noSignal, socklen_t(MemoryLayout<Int32>.size))
    var timeout = timeval(tv_sec: 0, tv_usec: 250_000)
    setsockopt(descriptor, SOL_SOCKET, SO_SNDTIMEO, &timeout, socklen_t(MemoryLayout<timeval>.size))
    guard inet_pton(AF_INET, host, &address.sin_addr) == 1 else {
        close(descriptor)
        return nil
    }
    let result = withUnsafePointer(to: &address) {
        $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { connect(descriptor, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
    }
    guard result == 0 else {
        close(descriptor)
        return nil
    }
    return descriptor
}

guard let options = Options(Array(CommandLine.arguments.dropFirst())), let port = options.port else {
    FileHandle.standardError.write(Data("usage: andarium-bluetooth-probe --port <port> [--host <ipv4>] [--seconds <n>] [--peers <file>] [--commands]\n".utf8))
    exit(2)
}

private func fail(_ message: String) -> Never {
    FileHandle.standardError.write(Data("andarium-bluetooth-probe: \(message)\n".utf8))
    exit(2)
}

/// The peripherals a peers file describes: `{"peers": [{"kind": "heart-rate" | "box" | "beacon", "name": "...",
/// "maxWrite": 20}]}`; `maxWrite`, if present, is the most the radio writes in one operation (the guest's MTU is
/// that and three). The key of a peripheral is made from its name, so a run names each one once.
private func loadPeers(_ path: String) -> [ScriptedPeripheral] {
    guard let data = FileManager.default.contents(atPath: path),
        let root = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
        let entries = root["peers"] as? [[String: Any]]
    else { fail("cannot read the peers file") }
    var peripherals: [ScriptedPeripheral] = []
    for entry in entries {
        guard let kind = entry["kind"] as? String else { fail("a peer has no kind") }
        let name = entry["name"] as? String
        let key = PeerKey(bytes: Array(("probe-" + (name ?? kind)).utf8.prefix(16)))
        switch kind {
        case "heart-rate": peripherals.append(.heartRate(key: key, name: name ?? "Heart"))
        case "box": peripherals.append(.box(key: key, name: name ?? "Box"))
        case "beacon": peripherals.append(.beacon(key: key, name: name ?? "Beacon"))
        default: fail("unknown peer kind \(kind)")
        }
        if peripherals.dropLast().contains(where: { $0.key == key }) { fail("a peer name is used twice") }
        if let maximum = entry["maxWrite"] as? Int, let peripheral = peripherals.last {
            guard (1...512).contains(maximum) else { fail("maxWrite is not within 1 to 512") }
            peripheral.maximumWriteWithoutResponse = maximum
            peripheral.maximumWriteWithResponse = maximum
        }
    }
    return peripherals
}

let scriptedPeers = options.peers.map(loadPeers) ?? []

// The deadline of the whole run, and of waiting for the guest's HAL.
let deadline = now() + UInt64(options.seconds) * BluetoothLimits.nanosecondsPerSecond
var descriptor: Int32?
while descriptor == nil, now() < deadline {
    descriptor = connectStream(host: options.host, port: port)
    if descriptor == nil { usleep(250_000) }
}
guard let stream = descriptor else {
    FileHandle.standardError.write(Data("andarium-bluetooth-probe: no HAL answered\n".utf8))
    exit(1)
}
say("connected")

private func text(_ address: HciAddress) -> String {
    address.bytes.reversed().map { String(format: "%02X", $0) }.joined(separator: ":")
}

private func hex(_ bytes: [UInt8]) -> String {
    bytes.prefix(16).map { String(format: "%02x", $0) }.joined() + (bytes.count > 16 ? "..." : "")
}

let radio = ScriptedRadio(clock: now)
let salt = HciController.systemRandom(32)
// What the bridge hands to its owner's queue (here one thread): run in the loop below, never inside a call.
var posted: [() -> Void] = []
let bridge = BluetoothBridge(radio: radio, salt: salt, clock: now, post: { posted.append($0) })
let address = HciAddress.randomLocal(using: HciController.systemRandom)
let controller = HciController(address: address, link: bridge, clock: now, log: { say("log \($0)") })
bridge.events = controller
radio.events = bridge
// The scripted radio follows the seam: it is silent until the bridge says the guest needs it, and then it is on.
radio.powerOnNeed = .on
for peripheral in scriptedPeers {
    radio.add(peripheral)
    say("peer \(peripheral.name ?? "") address \(text(PeerAddress.derive(salt: salt, key: peripheral.key)))")
}
controller.streamOpened()
bridge.streamChanged()

var hostFrames = BluetoothHostFrameReader()
/// What the guest sends, read a second time only to say what it is (the controller reads the same bytes).
var guestFrames = BluetoothGuestFrameReader()
var commands = 0
var seenOpcodes: Set<UInt16> = []
var commandBuffer: [UInt8] = []
var commandsOpen = options.commands
/// How many times the bridge has said the radio is needed, as far as the log has told.
var neededReported = 0
/// The peripherals whose services the `change` command has changed.
var changed: Set<PeerKey> = []

@MainActor private func peerName(_ key: PeerKey) -> String { radio.peripherals[key]?.name ?? "?" }

/// Says what the bridge asked of the radio since the last call.
@MainActor func report() {
    if radio.neededCount > neededReported {
        neededReported = radio.neededCount
        say("radio needed")
    }
    for call in radio.calls {
        switch call {
        case .scanning(let on, let duplicates): say("radio scan \(on ? "on" : "off")\(duplicates ? " duplicates" : "")")
        case .connect(let key): say("radio connect \(peerName(key))")
        case .cancelConnect(let key): say("radio cancel-connect \(peerName(key))")
        case .disconnect(let key): say("radio disconnect \(peerName(key))")
        case .discover(let key): say("radio discover \(peerName(key))")
        case .read(let key, _): say("radio read \(peerName(key))")
        case .write(let key, _, let value, let withResponse):
            say("radio write \(peerName(key)) \(withResponse ? "response" : "command") \(value.count) \(hex(value))")
        case .setNotify(let key, _, let on): say("radio notify \(peerName(key)) \(on ? "on" : "off")")
        case .readRSSI(let key): say("radio rssi \(peerName(key))")
        }
    }
    radio.clearCalls()
}

/// Writes what the controller has for the guest; false when the stream failed.
@MainActor func flush() -> Bool {
    while controller.outputByteCount > 0 {
        let bytes = controller.peekOutput(maxBytes: BluetoothLimits.streamReadBuffer)
        let sent = bytes.withUnsafeBytes { Darwin.send(stream, $0.baseAddress, $0.count, 0) }
        if sent < 0, errno == EINTR { continue }
        guard sent > 0 else { return false }
        for frame in hostFrames.feed(bytes.prefix(sent)).frames {
            switch frame {
            case .control(let kind, _): say("host control \(kind)")
            default: break
            }
        }
        controller.consumeOutput(sent)
    }
    return true
}

/// Runs what the radio has due, what the bridge posted and what the controller has for the guest, until
/// nothing moves (bounded). False when the stream failed.
@MainActor func settle() -> Bool {
    for _ in 0..<256 {
        var moved = false
        radio.run()
        while !posted.isEmpty {
            moved = true
            posted.removeFirst()()
        }
        controller.tick()
        bridge.tick()
        report()
        if controller.outputByteCount > 0 {
            moved = true
            guard flush() else { return false }
        }
        if !moved { break }
    }
    return true
}

/// What the run has counted so far, as the lines the end of the run prints (after the word `status`).
@MainActor func printStatus() {
    let counters = controller.counters
    let bridged = bridge.counters
    say("status commands \(counters.commandsAnswered) violations \(counters.totalViolationCloses) "
        + "unknown-opcodes \(counters.unknownCommands) advertisements \(bridged.advertisementsHeard) "
        + "att-requests \(bridged.attRequests) notifications \(bridged.notificationsSent) "
        + "indications \(bridged.indicationsSent) pairing-refused \(bridged.pairingRefused) "
        + "links \(counters.linksOpened) stream-opens \(counters.streamOpens)")
    for opcode in counters.unknownOpcodes { say("status unknown-opcode 0x\(String(format: "%04x", opcode))") }
    say("status opcodes " + seenOpcodes.sorted().map { String(format: "0x%04x", $0) }.joined(separator: " "))
    say("status end")
}

/// One line of a command from the test: `status` prints the counters, `change <name>` changes the
/// services of a peripheral (it takes a characteristic, then loses it again), `lose <name>` takes it out
/// of range and ends its link, `appear <name>` brings it back, `push <name> <service> <characteristic>
/// <hex>` makes the peripheral send that value for the characteristic (positions in its services).
@MainActor func run(command line: String) {
    let words = line.split(separator: " ").map(String.init)
    if words == ["status"] {
        printStatus()
        return
    }
    if words.count == 5, words[0] == "push", let service = Int(words[2]), let characteristic = Int(words[3]),
        let peripheral = scriptedPeers.first(where: { $0.name == words[1] }), service >= 0, characteristic >= 0,
        service < peripheral.services.count, characteristic < peripheral.services[service].characteristics.count,
        words[4].count % 2 == 0, words[4].count <= 1024
    {
        var value: [UInt8] = []
        var index = words[4].startIndex
        while index < words[4].endIndex {
            let next = words[4].index(index, offsetBy: 2)
            guard let byte = UInt8(words[4][index..<next], radix: 16) else {
                say("command \(line) unknown")
                return
            }
            value.append(byte)
            index = next
        }
        radio.notify(peripheral.key, service: service, characteristic: characteristic, value: value)
        say("command \(words[0]) \(words[1]) \(words[2]) \(words[3]) done")
        return
    }
    guard words.count == 2, let peripheral = scriptedPeers.first(where: { $0.name == words[1] }) else {
        say("command \(line) unknown")
        return
    }
    switch words[0] {
    case "change":
        radio.changeDatabase(peripheral.key) {
            guard !$0.isEmpty else { return }
            if changed.remove(peripheral.key) != nil {
                if !$0[0].characteristics.isEmpty { $0[0].characteristics.removeLast() }
            } else {
                changed.insert(peripheral.key)
                $0[0].characteristics.append(.init(uuid: BluetoothUUID(short: 0x2a99), properties: 0x02, value: [1]))
            }
        }
    case "lose": radio.lose(peripheral.key)
    case "appear": peripheral.present = true
    default:
        say("command \(line) unknown")
        return
    }
    say("command \(line) done")
}

@MainActor func readCommands() {
    var chunk = [UInt8](repeating: 0, count: 256)
    let count = read(0, &chunk, chunk.count)
    guard count > 0 else {
        commandsOpen = false
        return
    }
    commandBuffer += chunk[0..<count]
    // A line without its end is a command that never ends: past a bound it is dropped.
    while let newline = commandBuffer.firstIndex(of: 10) {
        run(command: String(decoding: commandBuffer[0..<newline], as: UTF8.self))
        commandBuffer.removeSubrange(0...newline)
    }
    if commandBuffer.count > 1024 { commandBuffer.removeAll() }
}

var alive = settle()
var buffer = [UInt8](repeating: 0, count: BluetoothLimits.streamReadBuffer)
while alive, controller.violation == nil, now() < deadline {
    // One reading of the clock decides both whether to wait and for how long: the deadline may pass
    // between two readings, and the difference of the second from it would then be negative.
    let sampled = now()
    let wake = posted.isEmpty
        ? min(controller.nextDeadline ?? deadline, bridge.nextDeadline ?? deadline, radio.nextDeadline ?? deadline, deadline) : sampled
    let wait = wake > sampled ? Int32(min((wake - sampled) / BluetoothLimits.nanosecondsPerMillisecond + 1, 1000)) : 0
    var pollers = [pollfd(fd: stream, events: Int16(POLLIN), revents: 0)]
    if commandsOpen { pollers.append(pollfd(fd: 0, events: Int16(POLLIN), revents: 0)) }
    let ready = poll(&pollers, nfds_t(pollers.count), wait)
    if ready > 0 {
        if pollers[0].revents != 0 {
            let count = read(stream, &buffer, buffer.count)
            if count <= 0 {
                say("guest closed the stream")
                break
            }
            for frame in guestFrames.feed(buffer[0..<count]).frames {
                switch frame {
                case .control(let kind, _): say("guest control \(kind)")
                case .command(let opcode, _): seenOpcodes.insert(opcode)
                case .acl: break
                }
            }
            controller.receive(buffer[0..<count])
        }
        if pollers.count > 1, pollers[1].revents != 0 { readCommands() }
    }
    alive = settle()
    commands = controller.counters.commandsAnswered
}
controller.streamClosed()
close(stream)
let counters = controller.counters
let bridged = bridge.counters
say("commands \(commands)")
say("violations \(counters.totalViolationCloses)")
say("unknown-opcodes \(counters.unknownCommands)")
for opcode in counters.unknownOpcodes { say("unknown-opcode 0x\(String(format: "%04x", opcode))") }
say("advertisements \(bridged.advertisementsHeard)")
say("att-requests \(bridged.attRequests)")
say("notifications \(bridged.notificationsSent)")
say("indications \(bridged.indicationsSent)")
say("pairing-refused \(bridged.pairingRefused)")
say("done")
