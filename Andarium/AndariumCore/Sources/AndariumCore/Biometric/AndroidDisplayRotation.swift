// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// How Android has turned its screen, as the window manager says it: the quarter turns of its display, 0 for
/// its natural orientation, 1 for the device turned counter-clockwise (the top on the left), 3 for clockwise.
/// What the host proposes with the device's orientation is not what Android does: an application may hold
/// its own, so the control that answers Android's sensor reads the display's own rotation.
public enum AndroidDisplayRotation {
    /// The command whose output `quarterTurns(in:)` reads.
    public static let command = "dumpsys window displays | grep -E 'mRotation=|mCurrentRotation='"

    /// The rotation of the first display the output names; nil where it names none or something that is not a
    /// rotation.
    public static func quarterTurns(in output: String) -> Int? {
        for line in output.split(whereSeparator: \.isNewline) {
            if let turns = number(after: "mRotation=", in: line) { return turns }
            if let turns = constant(in: line) { return turns }
        }
        return nil
    }

    private static func number(after key: String, in line: Substring) -> Int? {
        guard let range = line.range(of: key) else { return nil }
        let digits = line[range.upperBound...].prefix(while: \.isNumber)
        guard digits.count == 1, let value = Int(digits), (0...3).contains(value) else { return nil }
        // "mRotation=12" is not a rotation: nothing may follow the digit but the end of the word.
        let rest = line[range.upperBound...].dropFirst(1)
        if let next = rest.first, next.isLetter || next.isNumber { return nil }
        return value
    }

    private static func constant(in line: Substring) -> Int? {
        guard let range = line.range(of: "mCurrentRotation=ROTATION_") else { return nil }
        let word = line[range.upperBound...].prefix(while: \.isNumber)
        switch word {
        case "0": return 0
        case "90": return 1
        case "180": return 2
        case "270": return 3
        default: return nil
        }
    }
}
