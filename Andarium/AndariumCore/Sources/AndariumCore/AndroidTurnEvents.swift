// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What Android's events log says of a display turn. The window manager logs `configuration_changed` with the mask
/// of what changed in the global configuration each time its configuration changes, and a turn of the display, any
/// one of the four, is one of those lines (the accepted release does this, so no new release is needed). The line
/// asks for one read of the display's rotation (`AndroidDisplayRotation`); the line's own mask does not say which
/// way the display turned.
public enum AndroidTurnEvents {
    /// The stream Andarium keeps open in the guest's shell. `-T 1` starts at the end of the buffer, and the tag
    /// filter keeps the guest from writing anything else: an idle guest sends nothing.
    public static let command = "logcat -b events -T 1 -v epoch -s configuration_changed"

    /// `ActivityInfo.CONFIG_WINDOW_CONFIGURATION`: the window's bounds, rotation and windowing mode changed.
    public static let windowConfiguration: UInt32 = 0x2000_0000

    private static let tag = "configuration_changed:"

    /// The mask of a `configuration_changed` line, as the bits of the signed 32-bit number the log prints; nil for
    /// any other line.
    public static func mask(in line: String) -> UInt32? {
        guard let range = line.range(of: tag) else { return nil }
        // The tag's own word: "not_configuration_changed" is another event.
        if range.lowerBound > line.startIndex {
            let before = line[line.index(before: range.lowerBound)]
            guard before == " " || before == "\t" else { return nil }
        }
        let number = line[range.upperBound...].drop(while: { $0 == " " || $0 == "\t" })
        let digits = number.prefix(while: { $0.isASCII && ($0.isNumber || $0 == "-") })
        guard let value = Int32(digits) else { return nil }
        return UInt32(bitPattern: value)
    }

    /// Whether the line is one that the display may have turned with.
    public static func asksForRead(_ line: String) -> Bool {
        (mask(in: line) ?? 0) & windowConfiguration != 0
    }
}

/// Splits the stream's text into lines. A line that does not end within `limit` bytes is dropped with its tail:
/// the stream carries short lines only.
public struct AndroidTurnLineReader: Sendable {
    public static let limit = 4096

    private var pending = Data()
    private var dropping = false

    public init() {}

    public mutating func feed(_ data: Data) -> [String] {
        var lines: [String] = []
        for byte in data {
            if byte == 0x0A {
                if !dropping {
                    var line = pending
                    if line.last == 0x0D { line.removeLast() }
                    if !line.isEmpty { lines.append(String(decoding: line, as: UTF8.self)) }
                }
                pending.removeAll(keepingCapacity: true)
                dropping = false
            } else if !dropping {
                if pending.count >= Self.limit {
                    pending.removeAll(keepingCapacity: true)
                    dropping = true
                } else {
                    pending.append(byte)
                }
            }
        }
        return lines
    }
}

/// The events stream on an adb connection: it opens the command, calls `opened` once adbd has taken it, and
/// `line` for each line that asks for a read. It returns when the guest ends the stream, and throws when the
/// stream or the connection breaks (a cancel or a shutdown of the transport included).
public enum AndroidTurnStream {
    public static func run(on connection: AdbConnection, opened: () -> Void, line: () -> Void) throws {
        let stream = try connection.open(AdbConnection.shellService(AndroidTurnEvents.command))
        defer { stream.close() }
        opened()
        var decoder = ShellV2Decoder()
        var reader = AndroidTurnLineReader()
        while let chunk = try stream.read() {
            for packet in try decoder.feed(chunk) {
                switch packet.id {
                case ShellPacket.stdout:
                    for text in reader.feed(packet.data) where AndroidTurnEvents.asksForRead(text) { line() }
                case ShellPacket.exit:
                    return
                default:
                    break
                }
            }
        }
        // A stream that ends inside a packet was cut, whatever it had said before.
        guard decoder.pendingBytes == 0 else {
            throw AdbError.protocolViolation("the events stream ended inside a packet")
        }
    }
}
