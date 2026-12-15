// SPDX-License-Identifier: GPL-2.0-or-later

/// The whole-GiB positions a storage ruler offers, including its minimum.
public enum CapacityStops {
    /// Walks from the range's lower bound in positive `step` increments.
    /// A cap below the lower bound leaves the minimum as the only position.
    public static func gibibytes(in range: ClosedRange<Int>, step: Int, cappedAt maximum: Int) -> [Int] {
        precondition(step > 0)
        let top = max(range.lowerBound, min(maximum, range.upperBound))
        return Array(stride(from: range.lowerBound, through: top, by: step))
    }
}
