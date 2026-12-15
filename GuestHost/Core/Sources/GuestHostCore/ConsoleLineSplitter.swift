// SPDX-License-Identifier: GPL-2.0-or-later

/// Frames console chunks for the caller's own marker parser. A line ends
/// at either CR or LF. Overlong lines are discarded through the next delimiter.
public struct ConsoleLineSplitter: Sendable {
    public static let maximumLineBytes = 4096

    private var pending = ""
    private var discarding = false

    public init() {}

    /// Calls the marker parser for each complete line in a chunk. Reading
    /// scalars treats CR and LF as delimiters even when they form one Character.
    public mutating func feed(_ text: String, onLine: (String) -> Void) {
        for scalar in text.unicodeScalars {
            if scalar == "\n" || scalar == "\r" {
                if !discarding { onLine(pending) }
                reset()
            } else if !discarding {
                pending.unicodeScalars.append(scalar)
                if pending.utf8.count > Self.maximumLineBytes {
                    pending.removeAll(keepingCapacity: true)
                    discarding = true
                }
            }
        }
    }

    /// Drops an unfinished line at a guest restart.
    public mutating func reset() {
        pending.removeAll(keepingCapacity: true)
        discarding = false
    }
}
