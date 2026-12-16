// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import AndariumCore

struct AndroidDisplayRotationTests {
    @Test(arguments: [("mRotation=0", 0), ("  mRotation=1 mUserRotation=USER_ROTATION_FREE", 1), ("mRotation=3", 3)])
    func aRotationNumberIsTheQuarterTurns(line: String, turns: Int) {
        #expect(AndroidDisplayRotation.quarterTurns(in: line) == turns)
    }

    @Test(arguments: [
        ("mCurrentRotation=ROTATION_0", 0), ("mCurrentRotation=ROTATION_90", 1),
        ("mCurrentRotation=ROTATION_180", 2), ("mCurrentRotation=ROTATION_270", 3),
    ])
    func aRotationConstantIsTheQuarterTurns(line: String, turns: Int) {
        #expect(AndroidDisplayRotation.quarterTurns(in: line) == turns)
    }

    @Test func theFirstDisplayWins() {
        let output = "  mRotation=1\n  mRotation=0\n"
        #expect(AndroidDisplayRotation.quarterTurns(in: output) == 1)
    }

    @Test(arguments: [
        "", "no rotation here", "mRotation=4", "mRotation=12", "mRotation=x", "mCurrentRotation=ROTATION_45",
    ])
    func anythingElseIsNoRotation(output: String) {
        #expect(AndroidDisplayRotation.quarterTurns(in: output) == nil)
    }
}
