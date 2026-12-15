// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// Home's arrangement follows the size of its space and nothing else.
struct HomeArrangementTests {
    private func arrangement(_ width: CGFloat, _ height: CGFloat) -> HomeArrangement {
        HomeArrangement(size: CGSize(width: width, height: height))
    }

    @Test func aPhoneIsNarrowWhicheverWayItIsHeld() {
        #expect(arrangement(393, 759) == .narrow)
        #expect(arrangement(430, 392) == .narrow)
        #expect(arrangement(667, 375) == .narrow)
    }

    @Test func anIPadInPortraitIsTallAndInLandscapeWide() {
        // An iPad mini 6 without the bars: 744 by 975 portrait, 1133 by 650 landscape.
        #expect(arrangement(744, 975) == .tall)
        #expect(arrangement(1133, 650) == .wide)
        // An iPad Pro 13-inch.
        #expect(arrangement(1032, 1260) == .tall)
        #expect(arrangement(1376, 975) == .wide)
    }

    @Test func aWindowFollowsItsOwnSizeAsItIsResized() {
        // Split View and Stage Manager: the width decides narrow against the rest, and a window
        // wider than tall is wide.
        #expect(arrangement(507, 1000) == .narrow)
        #expect(arrangement(699.5, 400) == .narrow)
        #expect(arrangement(700, 1000) == .tall)
        #expect(arrangement(700, 700) == .tall)
        #expect(arrangement(701, 700) == .wide)
        #expect(arrangement(900, 600) == .wide)
        #expect(arrangement(900, 1200) == .tall)
    }

    @Test func theColumnsAreOneUnlessTheArrangementIsWide() {
        #expect(HomeArrangement.narrow.columns == 1)
        #expect(HomeArrangement.tall.columns == 1)
        #expect(HomeArrangement.wide.columns == 2)
    }

    /// What the keyboard did before Home ignored it: its height came off the space, so a tall
    /// portrait iPad space turned wide. The size handed over is the space without the keyboard.
    @Test func aKeyboardsHeightTakenOffAPortraitSpaceWouldTurnItWide() {
        let space = CGSize(width: 744, height: 975)
        #expect(HomeArrangement(size: space) == .tall)
        let shortened = CGSize(width: space.width, height: space.height - 340)
        #expect(HomeArrangement(size: shortened) == .wide, "why the space must not shrink under a keyboard")
    }
}
