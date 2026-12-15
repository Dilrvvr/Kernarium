// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The recovery code as a person writes it down and types it: its 15 bytes
/// (120 bits) as 24 Crockford base32 symbols and a check symbol, in five groups
/// of five. What the host stores and derives from is the 15 bytes
/// (`KeyStoreRecoveryFile`); this is only the text.
enum RecoveryCode {
    /// Crockford's 32 symbols: the digits and the letters but I, L, O and U.
    /// The check symbol is one of them too: nothing in the text needs a
    /// second or third keyboard layer.
    static let symbols = Array("0123456789ABCDEFGHJKMNPQRSTVWXYZ")
    static let separator: Character = "-"
    static let groupSize = 5
    static let dataSymbolCount = 24

    /// Why typed text is not a code. None says which symbol was wrong beyond
    /// the kind of fault: the screen asks for the whole code again.
    enum Fault: Error, Equatable, Sendable {
        /// Not 25 symbols once the separators are left out.
        case length
        /// A character that is no symbol of its place.
        case symbol
        /// 25 symbols whose check symbol is not the one the other 24 give.
        case check
    }

    /// GF(32) is the polynomials over two elements modulo x^5 + x^2 + 1.
    private static let reduction = 0b100101

    /// Multiplication by x in GF(32).
    private static func timesX(_ value: Int) -> Int {
        let shifted = value << 1
        return shifted & 0b100000 != 0 ? shifted ^ reduction : shifted
    }

    /// The check symbol is the weighted sum of the 24 symbols over GF(32): the
    /// symbol in place i (0 to 23) has weight x^(24 - i), so the check symbol
    /// itself, the 25th, has weight x^0 = 1 and the weighted sum of all 25 is zero. The
    /// weights are distinct and none is zero (x has order 31, which is prime,
    /// and 25 is below it). A wrong symbol in any place therefore changes the
    /// sum by a nonzero amount, and two neighbours that differ, swapped, change
    /// it by their difference times the difference of two different weights,
    /// also nonzero: both are always found, the check symbol's place included.
    /// (Horner's rule on the weights.)
    private static func checkValue(of values: [Int]) -> Int {
        values.reduce(0) { timesX($0 ^ $1) }
    }

    /// The 24 symbol values of a code, 5 bits each.
    private static func symbolValues(of code: Data) -> [Int]? {
        guard code.count == KeyStoreRecoveryFile.codeLength else { return nil }
        var buffer = 0
        var bits = 0
        var values: [Int] = []
        for byte in code {
            buffer = (buffer << 8) | Int(byte)
            bits += 8
            while bits >= 5 {
                bits -= 5
                values.append((buffer >> bits) & 31)
            }
            buffer &= (1 << bits) - 1
        }
        return values
    }

    /// The check symbol of a code.
    static func checkSymbol(of code: Data) -> Character? {
        symbolValues(of: code).map { symbols[checkValue(of: $0)] }
    }

    /// The code as it is shown: 25 symbols in five groups of five.
    static func text(of code: Data) -> String? {
        guard let values = symbolValues(of: code) else { return nil }
        let symbolsOut = values.map { symbols[$0] } + [symbols[checkValue(of: values)]]
        return stride(from: 0, to: symbolsOut.count, by: groupSize)
            .map { String(symbolsOut[$0 ..< min($0 + groupSize, symbolsOut.count)]) }
            .joined(separator: String(separator))
    }

    /// The 15 bytes of typed text. The text is first folded as the compatibility
    /// mapping of Unicode does (full-width letters and digits, a full-width
    /// hyphen or space of a Japanese or Chinese keyboard). Letters may be of
    /// either case; separators (hyphens, dashes, the minus sign, the long-vowel
    /// mark and spaces) are left out wherever they are; O reads as 0, and I and
    /// L as 1.
    static func code(from text: String) throws -> Data {
        var typed: [Character] = []
        for scalar in text.precomposedStringWithCompatibilityMapping.unicodeScalars {
            if scalar == "-" || (0x2010 ... 0x2015).contains(scalar.value) || scalar.value == 0x2212 || scalar.value == 0x30FC
                || CharacterSet.whitespacesAndNewlines.contains(scalar) {
                continue
            }
            guard scalar.isASCII else { throw Fault.symbol }
            var character = Character(scalar)
            if let upper = character.uppercased().first, character.isLetter { character = upper }
            switch character {
            case "O": character = "0"
            case "I", "L": character = "1"
            default: break
            }
            typed.append(character)
        }
        guard typed.count == dataSymbolCount + 1 else { throw Fault.length }
        // The 24 places and the check place take the same 32 symbols.
        let values = try typed.map { character -> Int in
            guard let value = symbols.firstIndex(of: character) else { throw Fault.symbol }
            return value
        }
        guard checkValue(of: Array(values.prefix(dataSymbolCount))) == values[dataSymbolCount] else { throw Fault.check }
        var buffer = 0
        var bits = 0
        var bytes = Data()
        for value in values.prefix(dataSymbolCount) {
            buffer = (buffer << 5) | value
            bits += 5
            if bits >= 8 {
                bits -= 8
                bytes.append(UInt8((buffer >> bits) & 0xff))
                buffer &= (1 << bits) - 1
            }
        }
        return bytes
    }
}
