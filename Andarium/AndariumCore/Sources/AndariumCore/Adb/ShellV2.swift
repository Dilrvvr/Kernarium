// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// One packet of adb's shell protocol v2 (AOSP `adb/shell_protocol.h`): an id
/// byte, a 32-bit little-endian length and the data. The protocol carries a
/// shell command's stdout, stderr and exit code on one stream.
public struct ShellPacket: Equatable, Sendable {
    public static let stdin: UInt8 = 0
    public static let stdout: UInt8 = 1
    public static let stderr: UInt8 = 2
    public static let exit: UInt8 = 3
    public static let closeStdin: UInt8 = 4
    public static let windowSizeChange: UInt8 = 5

    public var id: UInt8
    public var data: Data

    public init(id: UInt8, data: Data) {
        self.id = id
        self.data = data
    }

    public func encoded() -> Data {
        var bytes = Data([id])
        bytes.appendLittleEndian(UInt32(data.count))
        bytes.append(data)
        return bytes
    }
}

/// Splits a byte stream into shell packets. A packet may span several
/// messages, and a message may hold several packets.
public struct ShellV2Decoder: Sendable {
    /// No packet is larger than a message's payload.
    public static let maxPacket = AdbWire.maxData

    private var buffer = Data()

    public init() {}

    public mutating func feed(_ data: Data) throws -> [ShellPacket] {
        buffer.append(data)
        var packets: [ShellPacket] = []
        var offset = buffer.startIndex
        while buffer.endIndex - offset >= 5 {
            let length = Int(buffer.littleEndian32(at: offset - buffer.startIndex + 1))
            guard length <= Self.maxPacket else {
                throw AdbError.protocolViolation("a shell packet of \(length) bytes")
            }
            guard buffer.endIndex - offset >= 5 + length else { break }
            packets.append(ShellPacket(id: buffer[offset], data: Data(buffer[(offset + 5)..<(offset + 5 + length)])))
            offset += 5 + length
        }
        // Nothing taken, nothing moved: a packet that trickles in is not copied
        // again for every message.
        if offset > buffer.startIndex { buffer = Data(buffer[offset...]) }
        return packets
    }

    /// The id of the packet that has begun and not completely arrived, once its
    /// first byte is in.
    public var pendingID: UInt8? { buffer.first }

    /// Bytes of a packet that has not completely arrived.
    public var pendingBytes: Int { buffer.count }
}

/// What the interactive reader takes of a v2 shell's byte stream: standard
/// output as it arrives, and every other packet whole. A packet may span
/// several messages, and standard output is the tool's own byte stream, so the
/// bytes of a packet that has begun go on with each message and are not held
/// for the rest of it: whoever reads a frame of the tool sees its first byte
/// when it comes, which is what the frame's time limits run from.
struct ShellV2OutputDecoder {
    enum Piece: Equatable {
        /// Bytes of a standard-output packet; `begins` for the first of a packet.
        case stdout(Data, begins: Bool)
        /// A packet of any other kind, whole, or an empty standard-output one.
        case packet(ShellPacket)
    }

    private var header: [UInt8] = []
    private var id: UInt8 = 0
    private var inPayload = false
    private var remaining = 0
    private var begun = false
    private var held = Data()

    /// The id of the packet that has begun and not completely arrived, once its
    /// first byte is in.
    var pendingID: UInt8? { inPayload ? id : header.first }

    mutating func feed(_ data: Data) throws -> [Piece] {
        var pieces: [Piece] = []
        var offset = data.startIndex
        while offset < data.endIndex {
            if !inPayload {
                let take = min(5 - header.count, data.endIndex - offset)
                header.append(contentsOf: data[offset..<(offset + take)])
                offset += take
                guard header.count == 5 else { break }
                id = header[0]
                let length = Int(header[1]) | Int(header[2]) << 8 | Int(header[3]) << 16 | Int(header[4]) << 24
                header.removeAll(keepingCapacity: true)
                guard length <= ShellV2Decoder.maxPacket else {
                    throw AdbError.protocolViolation("a shell packet of \(length) bytes")
                }
                if length == 0 {
                    pieces.append(.packet(ShellPacket(id: id, data: Data())))
                    continue
                }
                inPayload = true
                remaining = length
                begun = false
            } else {
                let take = min(remaining, data.endIndex - offset)
                let bytes = data[offset..<(offset + take)]
                offset += take
                remaining -= take
                if id == ShellPacket.stdout {
                    pieces.append(.stdout(Data(bytes), begins: !begun))
                    begun = true
                } else {
                    held.append(bytes)
                    if remaining == 0 { pieces.append(.packet(ShellPacket(id: id, data: held))) }
                }
                if remaining == 0 {
                    inPayload = false
                    held = Data()
                }
            }
        }
        return pieces
    }
}

/// What a shell command left behind.
public struct ShellResult: Equatable, Sendable {
    public var stdout = Data()
    public var stderr = Data()
    /// The command's exit status; nil when the stream ended without one.
    public var exitCode: Int?

    public init(stdout: Data = Data(), stderr: Data = Data(), exitCode: Int? = nil) {
        self.stdout = stdout
        self.stderr = stderr
        self.exitCode = exitCode
    }

    public var text: String { String(decoding: stdout, as: UTF8.self) }
}

extension AdbConnection {
    /// The service string for a shell command with the v2 protocol and no
    /// terminal: separate stdout and stderr, no line-ending rewriting.
    public static func shellService(_ command: String) -> String {
        "shell,v2,raw:\(command)"
    }

    /// Runs a command in Android's shell and returns its output once it has
    /// exited. `onOutput` sees stdout as it arrives. Output beyond `limit`
    /// bytes of either stream is an error: this is for short commands.
    @discardableResult
    public func runShell(
        _ command: String, limit: Int = 1 << 20, onOutput: ((Data) -> Void)? = nil, sent: (() -> Void)? = nil
    ) throws -> ShellResult {
        let stream = try open(Self.shellService(command), sent: sent)
        defer { stream.close() }
        var decoder = ShellV2Decoder()
        var result = ShellResult()
        while let chunk = try stream.read() {
            for packet in try decoder.feed(chunk) {
                switch packet.id {
                case ShellPacket.stdout:
                    result.stdout.append(packet.data)
                    onOutput?(packet.data)
                case ShellPacket.stderr:
                    result.stderr.append(packet.data)
                case ShellPacket.exit:
                    result.exitCode = packet.data.first.map(Int.init)
                default:
                    break
                }
            }
            if result.stdout.count > limit || result.stderr.count > limit {
                throw AdbError.protocolViolation("more output than \(limit) bytes")
            }
        }
        // A stream that ends inside a packet was cut, whatever it had said before.
        guard decoder.pendingBytes == 0 else {
            throw AdbError.protocolViolation("the shell stream ended inside a packet")
        }
        return result
    }
}

/// `value` as one word of the guest's shell: in single quotes, with each
/// quote in it closed, escaped and opened again.
func quotedForShell(_ value: String) -> String {
    "'" + value.replacingOccurrences(of: "'", with: "'\\''") + "'"
}
