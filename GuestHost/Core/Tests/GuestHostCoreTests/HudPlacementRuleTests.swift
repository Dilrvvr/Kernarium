// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import GuestHostCore

private func rect(_ x: CGFloat, _ y: CGFloat, _ w: CGFloat, _ h: CGFloat) -> CGRect {
    CGRect(x: x, y: y, width: w, height: h)
}

/// The capsule `width` wide hung from `frame`, centred on it: the one the view
/// lays out (`StatsPill`, `capsuleHeight` tall, ends as round as it is tall).
private func capsule(in frame: CGRect, width: CGFloat) -> CGRect {
    CGRect(x: frame.midX - width / 2, y: frame.minY + HudPlacement.capsuleTop, width: width, height: HudPlacement.capsuleHeight)
}

struct HudPlacementRuleTests {
    private let window = rect(0, 0, 402, 874)
    private let safe = rect(0, 62, 402, 778)
    private let island = rect(131.5, 14, 139, 36.67)

    @Test func theCapsuleHangsFromTheHousingAsANoticeHangsFromTheCapsule() {
        #expect(HudPlacement.housingGap == HudPlacement.noticeGap)
        #expect(HudPlacement.housingGap == 8)
        #expect(HudPlacement.capsuleTop == 24 && HudPlacement.capsuleHeight == 40 && HudPlacement.noticeTopAlone == 36)
    }

    @Test func aHousingOverTheFrameRaisesTheFrameSoTheCapsuleSitsAGapBelowIt() {
        let hud = HudPlacement.frame(hangingFrom: safe, window: window, housing: island)
        #expect(capsule(in: hud, width: 234).minY == island.maxY + HudPlacement.housingGap)
        #expect(hud.minX == safe.minX && hud.width == safe.width, "the capsule stays centred on the frame")
        #expect(hud.maxY == safe.maxY, "the frame ends where the safe area ends")
        #expect(hud.minY < safe.minY, "the safe area keeps clear of the housing, so the frame rises")
        #expect(HudPlacement.lift(of: hud, from: safe) == safe.minY - hud.minY)
    }

    @Test func noHousingKeepsTheFrame() {
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: nil) == safe)
        #expect(HudPlacement.lift(of: safe, from: safe) == 0)
    }

    @Test func aWindowHeldSidewaysKeepsTheFrameForTheHousingIsAtTheSide() {
        let sideways = rect(0, 0, 874, 402)
        let frame = rect(62, 0, 750, 368)
        // The island of the same phone turned: at the leading side, in the safe area's inset.
        let housing = rect(14, 182.7, 36.67, 139)
        #expect(HudPlacement.frame(hangingFrom: frame, window: sideways, housing: housing) == frame)
        // Even a housing that reaches over the frame leaves it: the capsule hangs from the top edge.
        #expect(HudPlacement.frame(hangingFrom: frame, window: sideways, housing: rect(380, 0, 100, 40)) == frame)
    }

    @Test func aHousingBesideTheFrameIsNotInTheCapsulesWayAndKeepsTheFrame() {
        // The cover: the camera is in the strip beside the safe area, which it is told to run to the edge.
        let cover = rect(0, 0, 466, 678)
        let frame = rect(0, 0, 382, 644)
        #expect(HudPlacement.frame(hangingFrom: frame, window: cover, housing: rect(398.7, 28.3, 67.3, 39)) == frame)
        // One that touches the frame's edge only does not reach over it either.
        #expect(HudPlacement.frame(hangingFrom: frame, window: cover, housing: rect(382, 28.3, 84, 39)) == frame)
    }

    @Test func aHousingThatReachesOverTheFrameAtAnyPlaceRaisesIt() {
        let cover = rect(0, 0, 466, 678)
        let frame = rect(0, 0, 466, 644)
        let hud = HudPlacement.frame(hangingFrom: frame, window: cover, housing: rect(398.7, 28.3, 67.3, 39))
        #expect(capsule(in: hud, width: 234).minY == 67.3 + HudPlacement.housingGap)
    }

    @Test func aHousingThatIsNotARectangleChangesNothing() {
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: .null) == safe)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: .infinite) == safe)
        // Nor one with no room in it, or a number that is not finite: no housing.
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(200, 0, 0, 0)) == safe)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(200, 0, 40, 0)) == safe)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(200, 10, -40, 30)) == safe)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(200, .nan, 40, 30)) == safe)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(.infinity, 0, 40, 30)) == safe)
    }

    @Test func aHousingTheCapsuleCannotClearAboveTheFramesEndLeavesTheFrame() {
        // Below the housing there is no room for the capsule and its margin: the ordinary place stands.
        let low = rect(131.5, 800, 139, 66)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: low) == safe)
        // Just enough room: the capsule's bottom edge is the frame's.
        let room = safe.maxY - HudPlacement.capsuleHeight - HudPlacement.housingGap
        let fits = HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(131.5, room - 30, 139, 30))
        #expect(fits.minY == room + HudPlacement.housingGap - HudPlacement.capsuleTop && fits.maxY == safe.maxY)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(131.5, room - 29, 139, 30)) == safe)
        // A frame with no height of its own is not hung from.
        #expect(HudPlacement.frame(hangingFrom: rect(0, 62, 402, -25), window: window, housing: island) == rect(0, 62, 402, -25))
    }

    @Test func theNoticesFollowTheCapsuleByTheSameLift() {
        let lift: CGFloat = 27
        #expect(HudPlacement.capsuleTop(lift: 0) == 24)
        #expect(HudPlacement.capsuleTop(lift: lift) == -3, "rises above the safe area's top edge")
        #expect(HudPlacement.noticeTop(statsShowing: true) == 72)
        #expect(HudPlacement.noticeTop(statsShowing: false) == 36)
        // Below the capsule by its height and the gap, wherever the capsule is.
        #expect(
            HudPlacement.noticeTop(statsShowing: true, lift: lift)
                == HudPlacement.capsuleTop(lift: lift) + HudPlacement.capsuleHeight + HudPlacement.noticeGap)
        #expect(HudPlacement.noticeTop(statsShowing: false, lift: lift) == 9)
        // A lift larger than the room above the notices does not push them off the top.
        #expect(HudPlacement.noticeTop(statsShowing: false, lift: 80) == 0)
    }
}
