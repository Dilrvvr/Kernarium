// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import Testing

struct CapacityStopsTests {
    @Test(arguments: [
        (8, [16]), (16, [16]), (31, [16]), (32, [16, 32]),
        (49, [16, 32, 48]), (1000, [16, 32, 48, 64]),
    ])
    func theRangeStartsAtItsMinimumAndEndsAtTheLastStepAtOrBelowTheCap(
        maximum: Int, expected: [Int]
    ) {
        #expect(CapacityStops.gibibytes(in: 16...64, step: 16, cappedAt: maximum) == expected)
    }
}
