// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// A frame the guest's Bluetooth HAL sends to the host.
public enum BluetoothGuestFrame: Equatable, Sendable {
    /// An HCI command: the opcode and its parameters.
    case command(opcode: UInt16, parameters: [UInt8])
    /// An ACL packet: the handle with its packet boundary and broadcast flags
    /// as the HCI packet carries them, and the data.
    case acl(handleAndFlags: UInt16, data: [UInt8])
    /// The stack was started (`open`) or stopped (`closed`).
    case control(BluetoothWire.ControlKind, body: [UInt8])
}

/// A frame the host sends to the guest's Bluetooth HAL.
public enum BluetoothHostFrame: Equatable, Sendable {
    /// An HCI event: the code and its parameters.
    case event(code: UInt8, parameters: [UInt8])
    case acl(handleAndFlags: UInt16, data: [UInt8])
    /// The controller was reset and is ready (`ready`).
    case control(BluetoothWire.ControlKind, body: [UInt8])
}

/// The private Bluetooth stream on vsock 5561, between the guest's HAL
/// (which listens, accepts only the host and holds one stream) and the host
/// (which connects, as for motion and haptics). The host's controller emulates
/// an LE controller; the stream carries what the HCI transport (H4) carries.
/// All fields are little endian.
///
/// Each direction starts with an 8-byte hello: "KBLE", a `uint16` version (1)
/// and a `uint16` of flags (0). Then frames, each a type byte and:
///
/// - `0x01` command, guest to host: `uint16` opcode, `uint8` length, the
///   parameters;
/// - `0x02` ACL data, both ways: `uint16` handle with the packet boundary and
///   broadcast flags in its top four bits, `uint16` length (at most 251), the
///   data;
/// - `0x04` event, host to guest: `uint8` code, `uint8` length, the parameters;
/// - `0x80` control, both ways: `uint8` kind, `uint8` length (at most 32), the
///   body. Kinds: `0x01` open (guest: the stack was started), `0x02` ready
///   (host: the controller was reset and is ready), `0x03` closed (guest: the
///   stack was stopped).
///
/// Voice (`0x03`) and isochronous (`0x05`) data are never carried. Any other
/// frame type from the guest, a bad hello or none within five seconds, an ACL
/// packet or a control body over its bound, a control kind the guest does not
/// send, and a command or ACL packet before the controller is ready close the
/// stream (`BluetoothViolation`). The golden frames the guest's HAL shares are
/// in `tests/unit/andarium/fixtures`.
public enum BluetoothWire {
    public static let port: UInt32 = 5561
    public static let magic: [UInt8] = [0x4b, 0x42, 0x4c, 0x45]
    public static let version: UInt16 = 1

    /// The hello of either end.
    public static let hello: [UInt8] = magic + [UInt8(version & 0xff), UInt8(version >> 8), 0, 0]

    public enum FrameType: UInt8, Sendable {
        case command = 0x01
        case acl = 0x02
        case event = 0x04
        case control = 0x80
    }

    public enum ControlKind: UInt8, Sendable {
        case open = 0x01
        case ready = 0x02
        case closed = 0x03
    }

    // MARK: Encoding

    /// A frame as it goes on the stream. A body or data over the bound the
    /// format gives it is cut short of it (the controller never builds one).
    public static func encode(_ frame: BluetoothHostFrame) -> [UInt8] {
        switch frame {
        case .event(let code, let parameters):
            let body = parameters.prefix(BluetoothLimits.commandParameters)
            return [FrameType.event.rawValue, code, UInt8(body.count)] + body
        case .acl(let handleAndFlags, let data):
            let body = data.prefix(BluetoothLimits.aclData)
            return [FrameType.acl.rawValue, UInt8(handleAndFlags & 0xff), UInt8(handleAndFlags >> 8)]
                + [UInt8(body.count & 0xff), UInt8(body.count >> 8)] + body
        case .control(let kind, let body):
            let body = body.prefix(BluetoothLimits.controlBody)
            return [FrameType.control.rawValue, kind.rawValue, UInt8(body.count)] + body
        }
    }

    /// The same for the guest's end (the guest's HAL and the tests' fake guest).
    public static func encode(guest frame: BluetoothGuestFrame) -> [UInt8] {
        switch frame {
        case .command(let opcode, let parameters):
            let body = parameters.prefix(BluetoothLimits.commandParameters)
            return [FrameType.command.rawValue, UInt8(opcode & 0xff), UInt8(opcode >> 8), UInt8(body.count)] + body
        case .acl(let handleAndFlags, let data):
            return encode(BluetoothHostFrame.acl(handleAndFlags: handleAndFlags, data: data))
        case .control(let kind, let body):
            return encode(BluetoothHostFrame.control(kind, body: body))
        }
    }
}

/// The guest's frames out of a byte stream. Bytes arrive in any pieces; whole
/// frames come out in order. The hello comes first. A byte sequence that
/// breaks the format ends the stream's use: the owner closes it, and the
/// frames that arrived before the bad one still count. It never holds more than
/// one frame that has not all arrived, and looks at no more than
/// `BluetoothLimits.streamReadBuffer` bytes at a time.
public struct BluetoothGuestFrameReader: Sendable {
    public enum Failure: Error, Equatable, Sendable {
        case badHello
        case unknownFrameType(UInt8)
        case unknownControl(UInt8)
        case oversizedACL(Int)
        case oversizedControl(Int)

        public var violation: BluetoothViolation {
            switch self {
            case .badHello: .badHello
            case .unknownFrameType: .unknownFrameType
            case .unknownControl: .unknownControl
            case .oversizedACL: .oversizedACL
            case .oversizedControl: .oversizedControl
            }
        }
    }

    public struct Output: Sendable {
        /// The guest's hello was read (in this call).
        public var helloRead = false
        public var frames: [BluetoothGuestFrame] = []
        public var failure: Failure?
    }

    private var buffer: [UInt8] = []
    public private(set) var helloReceived = false

    public init() {}

    /// Bytes of a frame that has not all arrived.
    public var pendingByteCount: Int { buffer.count }

    public mutating func reset() {
        buffer.removeAll()
        helloReceived = false
    }

    public mutating func feed(_ bytes: some Collection<UInt8>) -> Output {
        var output = Output()
        var index = bytes.startIndex
        while index != bytes.endIndex, output.failure == nil {
            let end = bytes.index(index, offsetBy: BluetoothLimits.streamReadBuffer, limitedBy: bytes.endIndex) ?? bytes.endIndex
            buffer.append(contentsOf: bytes[index..<end])
            index = end
            parse(into: &output)
        }
        if output.failure != nil { buffer.removeAll() }
        return output
    }

    private mutating func parse(into output: inout Output) {
        var offset = 0
        defer { buffer.removeFirst(offset) }
        if !helloReceived {
            guard buffer.count >= BluetoothLimits.helloBytes else {
                // The bytes so far must already be the hello's start.
                if !BluetoothWire.hello.starts(with: buffer.prefix(min(buffer.count, 4))) { output.failure = .badHello }
                return
            }
            guard Array(buffer[0..<BluetoothLimits.helloBytes]) == BluetoothWire.hello else {
                output.failure = .badHello
                return
            }
            helloReceived = true
            output.helloRead = true
            offset = BluetoothLimits.helloBytes
        }
        while buffer.count - offset >= 1 {
            let type = buffer[offset]
            let available = buffer.count - offset
            switch BluetoothWire.FrameType(rawValue: type) {
            case .command:
                guard available >= 4 else { return }
                let length = Int(buffer[offset + 3])
                guard available >= 4 + length else { return }
                let opcode = UInt16(buffer[offset + 1]) | UInt16(buffer[offset + 2]) << 8
                output.frames.append(.command(opcode: opcode, parameters: Array(buffer[offset + 4..<offset + 4 + length])))
                offset += 4 + length
            case .acl:
                guard available >= 5 else { return }
                let length = Int(buffer[offset + 3]) | Int(buffer[offset + 4]) << 8
                guard length <= BluetoothLimits.aclData else {
                    output.failure = .oversizedACL(length)
                    return
                }
                guard available >= 5 + length else { return }
                let handleAndFlags = UInt16(buffer[offset + 1]) | UInt16(buffer[offset + 2]) << 8
                output.frames.append(.acl(handleAndFlags: handleAndFlags, data: Array(buffer[offset + 5..<offset + 5 + length])))
                offset += 5 + length
            case .control:
                guard available >= 3 else { return }
                let length = Int(buffer[offset + 2])
                guard length <= BluetoothLimits.controlBody else {
                    output.failure = .oversizedControl(length)
                    return
                }
                guard let kind = BluetoothWire.ControlKind(rawValue: buffer[offset + 1]), kind != .ready else {
                    output.failure = .unknownControl(buffer[offset + 1])
                    return
                }
                guard available >= 3 + length else { return }
                output.frames.append(.control(kind, body: Array(buffer[offset + 3..<offset + 3 + length])))
                offset += 3 + length
            case .event, nil:
                output.failure = .unknownFrameType(type)
                return
            }
        }
    }
}
