// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Masks identifying values and log shapes (serial numbers, ADB keys, hardware
/// addresses, Bluetooth salts, IPv6 addresses and interface identifiers, UUIDs,
/// time zones, and host container paths) from guest diagnostic text.
public nonisolated enum GuestLogMasking {
    /// The kernel arguments whose value is taken out, and what stands in its
    /// place: the first line may be the end of one of them.
    private static let sensitiveArguments: [(name: String, short: String, placeholder: String)] = [
        ("androidboot.kernarium.adb_key", "adb_key", "<masked>"),
        ("androidboot.kernarium.timezone", "timezone", "<time zone>"),
    ]

    /// `text` with what could tell an installation apart taken out, as well as
    /// what the bug report takes out (`DiagnosticRedaction`). By the name that
    /// carries a value:
    /// - the value of every `adb_key=` assignment (the kernel echoes its command
    ///   line, and the host's adb public key is on it), and of the same property
    ///   printed as `[...adb_key]: [value]`;
    /// - the value of `serialno=` and of the property `[...serialno]: [value]`
    ///   (the runtime masks the first in the record; this is the same rule again,
    ///   for a text that did not come from it);
    /// - the value of `timezone=` and of the property `[...timezone]: [value]`,
    ///   which tells the region the person is in, as `<time zone>`;
    /// - the value in init's `Init cannot set 'NAME' to 'VALUE'`, whichever
    ///   property it names (the properties come from the kernel's command line,
    ///   and the reason after it stays);
    /// - and, where the text begins in the middle of a line, the rest of an
    ///   assignment that was cut, or of a key cut inside its value.
    ///
    /// By value, wherever the text has it (`identifiers`): the serial number,
    /// the adb key, the hardware address in its colon, dash and plain spellings
    /// and the interface identifier an IPv6 address derives from it, and the
    /// time zone's name. By shape, whatever the value: any hardware address in
    /// its colon spelling, any IPv6 address (`maskedIPv6`), any UUID (a
    /// filesystem's, a container's), the application's own folders and the
    /// person's home folder.
    public static func masked(
        _ text: String, containers: [String] = [], identifiers: GuestIdentifiers = .none
    ) -> String {
        let masked = "<masked>"
        var result = maskedFirstLineFragment(text)
        for (pattern, template) in [
            (#"(adb_key=)\S*"#, "$1\(masked)"),
            (#"(adb_key\]: \[)[^\]]*"#, "$1\(masked)"),
            (#"(serialno=)\S*"#, "$1\(masked)"),
            (#"(serialno\]: \[)[^\]]*"#, "$1\(masked)"),
            (#"(timezone=)\S*"#, "$1<time zone>"),
            (#"(timezone\]: \[)[^\]]*"#, "$1<time zone>"),
            (#"(Init cannot set '[^']*' to ')[^']*(')"#, "$1\(masked)$2"),
        ] {
            result = result.replacingOccurrences(of: pattern, with: template, options: .regularExpression)
        }
        result = maskedKnownValues(result, identifiers)
        result = result.replacingOccurrences(
            of: #"\b[0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5}\b"#, with: "<address>", options: .regularExpression)
        // The folders go first: a container's path ends in a UUID, which the
        // rule for UUIDs would leave the rest of the path of.
        result = DiagnosticRedaction.redact(result, containers: containers)
        result = maskedIPv6(result)
        result = maskedInterfaceIdentifiers(result, identifiers)
        return maskedUUIDs(result)
    }

    /// A text cut at its start begins in the middle of a line. If the cut fell
    /// inside the argument that carries a key or a time zone, what is left is
    /// the name's tail and the value (`_key=AAAA...`), or the value's tail alone
    /// (`AAAA...==`, `Tokyo`): the first word is masked in either case. A value's
    /// tail is told from an ordinary word by what surrounds it: a key's tail
    /// looks like base64 (eight characters or more with its padding) and is not
    /// a plain word, and any other tail is one where the line goes on with
    /// arguments of the kernel's command line. The log's own text always begins
    /// at a whole line, so this is for a text that does not.
    private static func maskedFirstLineFragment(_ text: String) -> String {
        let end = text.firstIndex(where: { $0 == "\n" }) ?? text.endIndex
        let line = text[..<end]
        let wordEnd = line.firstIndex(where: { $0 == " " || $0 == "\t" }) ?? line.endIndex
        let word = String(line[..<wordEnd])
        let rest = text[wordEnd...]
        // A key's tail looks like base64 and is not a plain word: it has a
        // digit, a sign, or a capital after its first letter.
        if word.count >= 8, word.range(of: #"^[A-Za-z0-9+/]+={0,2}$"#, options: .regularExpression) != nil,
           word.contains(where: \.isNumber) || word.contains(where: { "+/=".contains($0) })
            || word.dropFirst().contains(where: \.isUppercase) {
            return "<masked>" + rest
        }
        if let equals = word.firstIndex(of: "=") {
            let name = word[..<equals]
            // A whole name is the ordinary rule's; a name's tail is a cut one.
            for argument in sensitiveArguments where argument.name.hasSuffix(name) && !name.hasSuffix(argument.short) {
                return String(word[...equals]) + argument.placeholder + rest
            }
            return text
        }
        // The tail of a value (`Tokyo`, `Aires`) in a line of the command line.
        if word.range(of: #"^[A-Za-z0-9_/+.-]+$"#, options: .regularExpression) != nil,
           rest.contains("androidboot.") {
            return "<masked>" + rest
        }
        return text
    }

    private static func escaped(_ text: String) -> String { NSRegularExpression.escapedPattern(for: text) }

    // MARK: By value

    /// `text` without `identifiers`: the adb key (at least eight characters)
    /// and the serial number where they stand as a whole word, the Bluetooth
    /// salts wherever they stand (it is 64 digits, so no word contains one by
    /// chance): as hexadecimal in either case, with a space or `:` between the
    /// bytes, and as base64 or base64url of the 32 bytes; a time zone's name (one with a `/`: `UTC` is too
    /// short a word to take out of a text), and the hardware addresses in every
    /// spelling a log writes them in (`addressSpellings`), in either case.
    private static func maskedKnownValues(_ text: String, _ identifiers: GuestIdentifiers) -> String {
        var result = text
        if let key = identifiers.adbKey, key.utf8.count >= 8 {
            result = result.replacingOccurrences(of: key, with: "<masked>")
        }
        for salt in identifiers.bluetoothSalts where salt.utf8.count >= 32 {
            result = maskedBluetoothSalt(result, salt)
        }
        if let serial = identifiers.serial, serial.utf8.count >= 4 {
            result = result.replacingOccurrences(
                of: "(?<![A-Za-z0-9])\(escaped(serial))(?![A-Za-z0-9])", with: "<masked>", options: .regularExpression)
        }
        for zone in identifiers.timeZones where zone.contains("/") {
            result = result.replacingOccurrences(
                of: "(?<![A-Za-z0-9_/+-])\(escaped(zone))(?![A-Za-z0-9_/+-])", with: "<time zone>",
                options: .regularExpression)
        }
        for address in identifiers.hardwareAddresses where address.count == 6 {
            result = result.replacingOccurrences(
                of: "(?<![0-9A-Fa-f])(?:\(addressSpellings(address).joined(separator: "|")))(?![0-9A-Fa-f])", with: "<address>",
                options: [.regularExpression, .caseInsensitive])
        }
        return result
    }

    /// The patterns of one hardware address, longest first, for one alternation: the six octets, and any run of three
    /// or more of them, most significant first and reversed (an HCI dump writes the address little-endian), with `:`,
    /// `-`, a space, `.` or nothing between them; the whole address in groups of four digits with `.`
    /// (`aabb.ccdd.eeff`), also reversed; and Android's anonymised form, which keeps the last two octets
    /// (`XX:XX:XX:XX:ee:ff`).
    private static func addressSpellings(_ address: [UInt8]) -> [String] {
        let forward = address.map { String(format: "%02x", $0) }
        var literals: Set<String> = []
        for order in [forward, Array(forward.reversed())] {
            for separator in [":", "-", " ", ".", ""] {
                for length in 3...6 {
                    for start in 0...(6 - length) {
                        literals.insert(order[start..<start + length].joined(separator: separator))
                    }
                }
            }
            literals.insert(stride(from: 0, to: 6, by: 2).map { order[$0] + order[$0 + 1] }.joined(separator: "."))
        }
        var patterns = literals.sorted { $0.count != $1.count ? $0.count > $1.count : $0 < $1 }.map(escaped)
        patterns.insert("[Xx]{2}:[Xx]{2}:[Xx]{2}:[Xx]{2}:\(forward[4]):\(forward[5])", at: 0)
        return patterns
    }

    /// A Bluetooth salt wherever it stands: as the file spells it in either case, with one space or `:` between its
    /// bytes, and as base64 or base64url, with or without padding, of its 32 bytes.
    private static func maskedBluetoothSalt(_ text: String, _ salt: String) -> String {
        var result = text.replacingOccurrences(of: salt, with: "<masked>", options: .caseInsensitive)
        let digits = Array(salt.utf8)
        guard digits.count == 64 else { return result }
        var bytes: [UInt8] = []
        for index in 0..<32 {
            guard let value = UInt8(String(decoding: digits[2 * index..<2 * index + 2], as: UTF8.self), radix: 16) else {
                return result
            }
            bytes.append(value)
        }
        let pairs = bytes.map { String(format: "%02x", $0) }
        for separator in [" ", ":"] {
            result = result.replacingOccurrences(
                of: pairs.joined(separator: separator), with: "<masked>", options: .caseInsensitive)
        }
        let padded = Data(bytes).base64EncodedString()
        let unpadded = String(padded.dropLast())
        let url = { (text: String) in text.replacingOccurrences(of: "+", with: "-").replacingOccurrences(of: "/", with: "_") }
        // The padded spellings first: the others are prefixes of them.
        for spelling in [padded, url(padded), unpadded, url(unpadded)] {
            result = result.replacingOccurrences(of: spelling, with: "<masked>")
        }
        return result
    }

    /// The interface identifier an IPv6 address takes from a hardware address
    /// (modified EUI-64: the universal/local bit flipped and `ff:fe` between
    /// the halves) in any spelling of its hextets (leading zeros or none, either
    /// case): `maskedIPv6` has taken the whole address, and this takes what
    /// stands without its prefix.
    private static func maskedInterfaceIdentifiers(_ text: String, _ identifiers: GuestIdentifiers) -> String {
        var result = text
        for address in identifiers.hardwareAddresses where address.count == 6 {
            let identifier = [address[0] ^ 0x02, address[1], address[2], 0xFF, 0xFE, address[3], address[4], address[5]]
            let hextets = stride(from: 0, to: 8, by: 2).map { index -> String in
                let value = Int(identifier[index]) << 8 | Int(identifier[index + 1])
                return "0{0,3}" + String(value, radix: 16)
            }
            result = result.replacingOccurrences(
                of: "(?<![0-9A-Fa-f:])\(hextets.joined(separator: ":"))(?![0-9A-Fa-f])", with: "<address>",
                options: [.regularExpression, .caseInsensitive])
        }
        return result
    }

    // MARK: By shape

    /// Every UUID, in either case: a filesystem's (mke2fs and the kernel print
    /// it when a disk is made and mounted) and a container's.
    private static func maskedUUIDs(_ text: String) -> String {
        text.replacingOccurrences(
            of: "(?<![0-9A-Za-z])[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}(?![0-9A-Za-z])",
            with: "<uuid>", options: .regularExpression)
    }

    /// Every IPv6 address as `<ipv6>`, in any spelling of it: eight groups,
    /// compressed with `::`, with leading zeros or without, either case, with
    /// an IPv4 address as its last two groups, and with a `%zone` that the
    /// text keeps. A link-local address that the guest derives from its hardware
    /// address names the installation. The loopback address and the
    /// unspecified one name nothing and stay.
    ///
    /// A candidate is a run of hexadecimal digits, `:` and `.` that stands
    /// apart from the words around it (a letter, a digit or `_` on either side
    /// is not a boundary: `std::add` is not an address) and is a whole address
    /// by the grammar: eight groups, or at most seven with one `::`. Times of
    /// day (`05:04:50`), hardware addresses (six groups), kernel timestamps,
    /// IPv4 addresses with or without a port and ordinary hexadecimal numbers
    /// are none. Punctuation that ends a sentence after an address is not part
    /// of it.
    private static func maskedIPv6(_ text: String) -> String {
        guard text.contains(":") else { return text }
        let scalars = Array(text.unicodeScalars)
        var output = String.UnicodeScalarView()
        var index = 0
        while index < scalars.count {
            guard isCandidateScalar(scalars[index]) else {
                output.append(scalars[index])
                index += 1
                continue
            }
            var end = index
            while end < scalars.count, isCandidateScalar(scalars[end]) { end += 1 }
            var start = index
            // A single colon that opens the run is the text's own (`address:fe80::1`).
            if scalars[start] == ":", start + 1 >= end || scalars[start + 1] != ":" {
                output.append(scalars[start])
                start += 1
            }
            let apart = start == 0 || !isWordScalar(scalars[start - 1])
            var stop = end
            while apart, stop > start {
                let after = stop == end ? (end < scalars.count ? scalars[end] : nil) : scalars[stop]
                if after.map({ !isWordScalar($0) }) ?? true,
                    let bytes = ipv6Bytes(scalars[start..<stop]) {
                    if isLoopbackOrUnspecified(bytes) {
                        stop = start
                    }
                    break
                }
                // The colon or dot of the text's own punctuation that follows an address.
                guard scalars[stop - 1] == ":" || scalars[stop - 1] == "." else {
                    stop = start
                    break
                }
                stop -= 1
            }
            if apart, stop > start {
                output.append(contentsOf: "<ipv6>".unicodeScalars)
                output.append(contentsOf: scalars[stop..<end])
            } else {
                output.append(contentsOf: scalars[start..<end])
            }
            index = end
        }
        return String(output)
    }

    private static func isCandidateScalar(_ scalar: Unicode.Scalar) -> Bool {
        scalar == ":" || scalar == "." || isHexScalar(scalar)
    }

    private static func isHexScalar(_ scalar: Unicode.Scalar) -> Bool {
        (scalar >= "0" && scalar <= "9") || (scalar >= "a" && scalar <= "f") || (scalar >= "A" && scalar <= "F")
    }

    private static func isWordScalar(_ scalar: Unicode.Scalar) -> Bool {
        isHexScalar(scalar) || (scalar >= "g" && scalar <= "z") || (scalar >= "G" && scalar <= "Z") || scalar == "_"
    }

    private static func isLoopbackOrUnspecified(_ bytes: [UInt8]) -> Bool {
        bytes.dropLast().allSatisfy { $0 == 0 } && bytes.last.map { $0 <= 1 } == true
    }

    /// The 16 bytes of `text` when it is an IPv6 address (RFC 4291: eight
    /// groups of one to four hexadecimal digits, one run of zero groups
    /// written `::`, and an IPv4 address in decimal for the last two groups).
    private static func ipv6Bytes(_ scalars: ArraySlice<Unicode.Scalar>) -> [UInt8]? {
        let text = String(String.UnicodeScalarView(scalars))
        guard text.contains(":"), !text.contains(":::") else { return nil }
        let halves = text.components(separatedBy: "::")
        guard halves.count <= 2 else { return nil }
        func groups(_ half: String, last: Bool) -> [UInt16]? {
            guard !half.isEmpty else { return [] }
            let words = half.split(separator: ":", omittingEmptySubsequences: false)
            var values: [UInt16] = []
            for (position, word) in words.enumerated() {
                if word.contains("."), last, position == words.count - 1 {
                    let octets = word.split(separator: ".", omittingEmptySubsequences: false)
                    guard octets.count == 4 else { return nil }
                    let numbers = octets.compactMap { $0.count <= 3 ? UInt16($0, radix: 10) : nil }
                    guard numbers.count == 4, numbers.allSatisfy({ $0 <= 255 }) else { return nil }
                    values += [numbers[0] << 8 | numbers[1], numbers[2] << 8 | numbers[3]]
                } else {
                    guard (1...4).contains(word.count), let value = UInt16(word, radix: 16) else { return nil }
                    values.append(value)
                }
            }
            return values
        }
        guard let head = groups(halves[0], last: halves.count == 1) else { return nil }
        var all = head
        if halves.count == 2 {
            guard let tail = groups(halves[1], last: true), head.count + tail.count <= 7 else { return nil }
            all += [UInt16](repeating: 0, count: 8 - head.count - tail.count) + tail
        }
        guard all.count == 8 else { return nil }
        return all.flatMap { [UInt8($0 >> 8), UInt8($0 & 0xFF)] }
    }
}
