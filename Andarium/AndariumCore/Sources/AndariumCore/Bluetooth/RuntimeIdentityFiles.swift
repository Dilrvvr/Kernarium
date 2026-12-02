// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation

/// The runtime's reader of an installation's identity files (`darwin/device/block/android_identity.cpp`), as the
/// application reads the same files: every rule of the runtime's grammar and values is here, so that a file the
/// runtime rejects (and replaced, or could not replace) is never taken for the installation's.
///
/// A file is a flat JSON object of members that are strings of printable ASCII with no escape, or plain non-negative
/// integers of at most nine digits with no sign and no leading zero. Whitespace is a space, a line feed, a tab or a
/// carriage return, and nothing may follow the object.
enum RuntimeIdentityFiles {
    enum Value: Equatable {
        case text(String)
        case number(UInt)

        var text: String? {
            if case .text(let text) = self { text } else { nil }
        }

        var number: UInt? {
            if case .number(let number) = self { number } else { nil }
        }
    }

    struct Member: Equatable {
        var key: String
        var value: Value
    }

    /// The runtime's `FlatObjectParser`: the members in order, or nil where the runtime's parser refuses the text.
    static func parse(_ data: Data) -> [Member]? {
        var parser = Parser(bytes: Array(data))
        return parser.parse()
    }

    private struct Parser {
        let bytes: [UInt8]
        var cursor = 0

        init(bytes: [UInt8]) { self.bytes = bytes }

        private var peek: UInt8 { cursor < bytes.count ? bytes[cursor] : 0 }

        private mutating func skipSpace() {
            while cursor < bytes.count, [0x20, 0x0a, 0x09, 0x0d].contains(bytes[cursor]) { cursor += 1 }
        }

        private mutating func expect(_ byte: UInt8) -> Bool {
            guard peek == byte else { return false }
            cursor += 1
            return true
        }

        mutating func parse() -> [Member]? {
            var members: [Member] = []
            skipSpace()
            guard expect(0x7b) else { return nil }
            skipSpace()
            if peek == 0x7d {
                cursor += 1
            } else {
                while true {
                    skipSpace()
                    guard let key = string() else { return nil }
                    skipSpace()
                    guard expect(0x3a) else { return nil }
                    skipSpace()
                    let value: Value
                    if peek == 0x22 {
                        guard let text = string() else { return nil }
                        value = .text(text)
                    } else {
                        guard let number = number() else { return nil }
                        value = .number(number)
                    }
                    members.append(Member(key: key, value: value))
                    skipSpace()
                    if peek == 0x2c {
                        cursor += 1
                        continue
                    }
                    guard expect(0x7d) else { return nil }
                    break
                }
            }
            skipSpace()
            return cursor == bytes.count ? members : nil
        }

        private mutating func string() -> String? {
            guard expect(0x22) else { return nil }
            var value: [UInt8] = []
            while cursor < bytes.count, bytes[cursor] != 0x22 {
                let character = bytes[cursor]
                cursor += 1
                guard character >= 0x20, character != 0x5c, character < 0x7f else { return nil }
                value.append(character)
            }
            guard expect(0x22) else { return nil }
            return String(decoding: value, as: UTF8.self)
        }

        private mutating func number() -> UInt? {
            let begin = cursor
            while cursor < bytes.count, (0x30...0x39).contains(bytes[cursor]) { cursor += 1 }
            let digits = bytes[begin..<cursor]
            guard !digits.isEmpty, digits.count <= 9, digits.count == 1 || digits.first != 0x30 else { return nil }
            return UInt(String(decoding: digits, as: UTF8.self))
        }
    }

    /// The members of the file keyed by name, only when the file has exactly `keys`, each once (the runtime refuses a
    /// repeated or an unknown member and any other count).
    static func members(_ data: Data, exactly keys: Set<String>) -> [String: Value]? {
        guard let members = parse(data), members.count == keys.count else { return nil }
        var found: [String: Value] = [:]
        for member in members {
            guard keys.contains(member.key), found[member.key] == nil else { return nil }
            found[member.key] = member.value
        }
        return found
    }

    // MARK: Values

    /// `validSerial`: 6 to 20 letters and digits, and not "unknown" in any case.
    static func isSerial(_ text: String) -> Bool {
        guard (6...20).contains(text.utf8.count), text.utf8.allSatisfy(isLetterOrDigit) else { return false }
        return text.lowercased() != "unknown"
    }

    private static func isLetterOrDigit(_ byte: UInt8) -> Bool {
        (0x30...0x39).contains(byte) || (0x41...0x5a).contains(byte) || (0x61...0x7a).contains(byte)
    }

    private static func hexValue(_ byte: UInt8) -> UInt8? {
        switch byte {
        case 0x30...0x39: byte - 0x30
        case 0x41...0x46: byte - 0x41 + 10
        case 0x61...0x66: byte - 0x61 + 10
        default: nil
        }
    }

    /// `parseMac`: `aa:bb:cc:dd:ee:ff`, of either case and nothing else.
    static func octets(_ text: String) -> [UInt8]? {
        let bytes = Array(text.utf8)
        guard bytes.count == 17 else { return nil }
        var octets: [UInt8] = []
        for index in 0..<6 {
            let offset = index * 3
            if index != 0, bytes[offset - 1] != 0x3a { return nil }
            guard let high = hexValue(bytes[offset]), let low = hexValue(bytes[offset + 1]) else { return nil }
            octets.append(high << 4 | low)
        }
        return octets
    }

    /// `validBluetoothAddress`: unicast, locally administered, and not `02:00:00:00:00:00`.
    static func isBluetoothAddress(_ octets: [UInt8]) -> Bool {
        (octets[0] & 0x03) == 0x02 && octets != [0x02, 0, 0, 0, 0, 0]
    }

    /// `validEthernetMac`: a Bluetooth address that is also none of the user network's default, the legacy Wi-Fi
    /// address, or an address of the user network's router and servers.
    static func isEthernetAddress(_ octets: [UInt8]) -> Bool {
        isBluetoothAddress(octets) && octets != [0x52, 0x54, 0x00, 0x12, 0x34, 0x56]
            && octets != [0x02, 0x15, 0xb2, 0x00, 0x00, 0x00] && Array(octets.prefix(5)) != [0x52, 0x55, 0x0a, 0x00, 0x02]
    }

    /// `parseBluetoothSalt` and `validBluetoothSalt`: 64 hexadecimal digits of either case, not all zero.
    static func salt(_ text: String) -> [UInt8]? {
        let bytes = Array(text.utf8)
        guard bytes.count == 64 else { return nil }
        var salt: [UInt8] = []
        for index in 0..<32 {
            guard let high = hexValue(bytes[2 * index]), let low = hexValue(bytes[2 * index + 1]) else { return nil }
            salt.append(high << 4 | low)
        }
        return salt.contains { $0 != 0 } ? salt : nil
    }

    // MARK: The files

    /// The identity file's serial number, only when the file is what the runtime accepts: exactly `schema` (1),
    /// `serialno` and `ethernet_mac`, each once, with values of the runtime's rules.
    static func identitySerial(_ data: Data) -> String? {
        guard let members = members(data, exactly: ["schema", "serialno", "ethernet_mac"]),
            members["schema"]?.number == 1, let serial = members["serialno"]?.text, isSerial(serial),
            let mac = members["ethernet_mac"]?.text, let octets = octets(mac), isEthernetAddress(octets)
        else { return nil }
        return serial
    }

    /// The Bluetooth file's address (the six octets in the order of the text) and salt, only when the file is what the
    /// runtime accepts for the installation whose serial number is `serial`: exactly `schema` (1), `serialno` (the
    /// same), `bluetooth_address` and `bluetooth_salt`.
    static func bluetoothValues(_ data: Data, serial: String) -> (address: [UInt8], salt: [UInt8])? {
        guard let members = members(data, exactly: ["schema", "serialno", "bluetooth_address", "bluetooth_salt"]),
            members["schema"]?.number == 1, members["serialno"]?.text == serial,
            let address = members["bluetooth_address"]?.text, let octets = octets(address), isBluetoothAddress(octets),
            let saltText = members["bluetooth_salt"]?.text, let salt = salt(saltText)
        else { return nil }
        return (octets, salt)
    }

    /// Whether the runtime could hold the installation's lock (`identity.lock` beside the identity file, opened for
    /// reading and writing without following a link): a start that cannot takes new values and keeps the files'. The
    /// lock is a regular file once a start has made it, so a name that is a directory, a link, a pipe or absent is not
    /// a lock the runtime held.
    static func lockUsable(besideIdentity identity: URL) -> Bool {
        let lock = identity.deletingLastPathComponent().appendingPathComponent(lockFile)
        let descriptor = open(lock.path, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
        guard descriptor >= 0 else { return false }
        defer { close(descriptor) }
        var details = stat()
        return fstat(descriptor, &details) == 0 && (details.st_mode & mode_t(S_IFMT)) == mode_t(S_IFREG)
    }

    static let lockFile = "identity.lock"
}
