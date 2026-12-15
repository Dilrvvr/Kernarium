// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore
@testable import AndariumFeedbackLogic

/// The controller's address and salt, taken out of a text wherever a log may have written them: an HCI dump writes
/// the address little-endian, a stack prints runs of it, Android anonymises all but its last two octets.
struct BluetoothIdentifierMaskTests {
    private let fileAddress = [UInt8]([0x0a, 0x51, 0x62, 0x73, 0x84, 0x95])
    private let fileSalt = "3b9f0a41c67d52e8a1904cf7be2358d6f01a7c34e9b8d5026ac1f7e38b4d9065"

    private func identifiers(address: [UInt8], salt: String) -> GuestIdentifiers {
        var identifiers = GuestIdentifiers()
        identifiers.add(controllerAddress: address, salt: salt)
        return identifiers
    }

    private func hex(_ bytes: [UInt8]) -> [String] { bytes.map { String(format: "%02x", $0) } }

    /// Every spelling of one address that a log may carry, in both cases where there are letters.
    private func spellings(_ address: [UInt8]) -> [String] {
        let forward = hex(address)
        var all: [String] = []
        for order in [forward, Array(forward.reversed())] {
            for separator in [":", "-", " ", ".", ""] {
                all.append(order.joined(separator: separator))
                // Runs of three to five octets, from either end and from the middle.
                for length in 3...5 { for start in 0...(6 - length) { all.append(order[start..<start + length].joined(separator: separator)) } }
            }
            all.append("\(order[0])\(order[1]).\(order[2])\(order[3]).\(order[4])\(order[5])")
        }
        all.append("XX:XX:XX:XX:\(forward[4]):\(forward[5])")
        all.append("xx:xx:xx:xx:\(forward[4]):\(forward[5])")
        return all
    }

    private func check(address: [UInt8], salt: String) {
        let known = identifiers(address: address, salt: salt)
        for spelling in spellings(address) {
            for variant in [spelling, spelling.uppercased()] {
                let line = "[ 1.0] btif: link \(variant) up"
                let masked = SendFeedbackStartLog.masked(line, identifiers: known)
                #expect(masked == "[ 1.0] btif: link <address> up", "\(variant) -> \(masked)")
            }
        }
        // The salt in each of its spellings.
        let bytes = stride(from: 0, to: 64, by: 2).map { UInt8(salt.dropFirst($0).prefix(2), radix: 16)! }
        let padded = Data(bytes).base64EncodedString()
        let url = { (text: String) in text.replacingOccurrences(of: "+", with: "-").replacingOccurrences(of: "/", with: "_") }
        let forms = [
            salt, salt.uppercased(), hex(bytes).joined(separator: " "), hex(bytes).joined(separator: ":"),
            hex(bytes).joined(separator: " ").uppercased(), hex(bytes).joined(separator: ":").uppercased(),
            padded, String(padded.dropLast()), url(padded), url(String(padded.dropLast())),
        ]
        for form in forms {
            let masked = SendFeedbackStartLog.masked("[ 1.0] key=\(form); end", identifiers: known)
            #expect(masked == "[ 1.0] key=<masked>; end", "\(form) -> \(masked)")
        }
    }

    @Test func everySpellingOfAFilesAddressAndSaltIsTakenOut() {
        check(address: fileAddress, salt: fileSalt)
        // The salt of the file the Bluetooth runs with and the run's own are both known.
        var both = identifiers(address: fileAddress, salt: fileSalt)
        let other = String(repeating: "c4", count: 32)
        both.add(controllerAddress: [0x06, 0x11, 0x22, 0x33, 0x44, 0x55], salt: other)
        #expect(SendFeedbackStartLog.masked("a \(other) b \(fileSalt) c 06:11:22:33:44:55 0a:51:62:73:84:95", identifiers: both)
            == "a <masked> b <masked> c <address> <address>")
    }

    @Test func everySpellingOfARunsOwnValuesIsTakenOut() {
        for seed in 1...4 {
            var state = UInt64(seed) &* 0x9e37_79b9_7f4a_7c15
            let values = ControllerIdentity.runOnly(random: { count in
                (0..<count).map { _ in
                    state = state &* 6_364_136_223_846_793_005 &+ 1_442_695_040_888_963_407
                    return UInt8(truncatingIfNeeded: state >> 33)
                }
            })
            check(address: values.addressOctets, salt: values.saltText)
        }
    }

    @Test func textThatOnlyResemblesTheValuesStays() {
        let known = identifiers(address: fileAddress, salt: fileSalt)
        for line in [
            // Two octets of the address, alone.
            "[ 1.0] pair 0a:51 and 84:95 and 51-62 and 0a.51",
            // Octets of other addresses, and runs that share only two of this one's.
            "[ 1.0] peer de:ad:be:ef and 0a:51:ff:ee:dd and ff:ee:dd:62:73 and 73-84-ff and 8495",
            // A longer run of hexadecimal digits that holds the octets inside it.
            "[ 1.0] hash 10a5162738495ff and 0a516273849 and ff0a5162",
            // Another salt, and a fragment of this one.
            "[ 1.0] salt \(String(fileSalt.reversed())) \(fileSalt.prefix(40))",
            // Android's anonymised form of another address.
            "[ 1.0] XX:XX:XX:XX:12:34 and XX:XX:XX:XX:84:96 and XX:XX:XX:84:95",
            "[ 1.0] plain words: 0a 51 and 62 73 are four numbers",
        ] {
            let masked = SendFeedbackStartLog.masked(line, identifiers: known)
            #expect(masked == line, "\(line) -> \(masked)")
        }
    }

    @Test func theValuesAreTakenOutOfAWholeStartLog() {
        let known = identifiers(address: fileAddress, salt: fileSalt)
        let output = """
            [ 1.0] bt: local 95:84:73:62:51:0a (hci dump)
            [ 1.1] bt: 0a51.6273.8495 and XX:XX:XX:XX:84:95
            [ 1.2] bt: \(fileSalt.uppercased())
            """
        let text = SendFeedbackStartLog.text(
            step: "Startup", seconds: 5, kind: .normal, restarts: 0, console: output + "\n", identifiers: known)
        #expect(text.contains("[ 1.0] bt: local <address> (hci dump)"))
        #expect(text.contains("[ 1.1] bt: <address> and <address>"))
        #expect(text.contains("[ 1.2] bt: <masked>"))
    }
}
