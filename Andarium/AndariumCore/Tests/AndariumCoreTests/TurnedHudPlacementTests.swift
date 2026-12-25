// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

// Where the capsule and the notices hang from the person's top in each turn, and how the closed keys' touch frame
// leaves them room (`TurnedHudPlacement`, `ClosedKeysPlacement`).

struct TurnedHudPlacementTests {
    private static let sideways: [AndroidTurn] = [.left, .right]
    private static let straight: [AndroidTurn] = [.upright, .upsideDown]

    @Test func theRoomNextToTheKeysIsTheirGlassAndEightPoints() {
        #expect(ClosedKeysPlacement.glassReach == ClosedKeysPlacement.edgeInset + ClosedKeysPlacement.glassWidth)
        #expect(ClosedKeysPlacement.glassReach == 12)
        #expect(ClosedKeysPlacement.neighbourInset == ClosedKeysPlacement.glassReach + 8)
        #expect(ClosedKeysPlacement.neighbourInset == 20)
        #expect(TurnedHudPlacement.sidewaysFirstPiece == ClosedKeysPlacement.neighbourInset)
        #expect(TurnedHudPlacement.keysAtFoot == ClosedKeysPlacement.neighbourInset)
    }

    /// Upright and upside down the numbers are the statistics capsule's own, with the housing's lift.
    @Test(arguments: straight, [CGFloat(0), 30])
    func uprightAndUpsideDownKeepTheCapsulesOwnNumbers(turn: AndroidTurn, lift: CGFloat) {
        #expect(TurnedHudPlacement.capsuleTop(turn: turn, lift: lift) == HudPlacement.capsuleTop(lift: lift))
        for stats in [true, false] {
            #expect(
                TurnedHudPlacement.noticeTop(turn: turn, statsShowing: stats, lift: lift)
                    == HudPlacement.noticeTop(statsShowing: stats, lift: lift), "stats \(stats)")
        }
        #expect(TurnedHudPlacement.capsuleTop(turn: turn) == 24)
        #expect(TurnedHudPlacement.noticeTop(turn: turn, statsShowing: false) == 36)
        #expect(TurnedHudPlacement.noticeTop(turn: turn, statsShowing: true) == 72)
    }

    /// Sideways the first piece, whichever it is, hangs 20 points from the person's top; the notices keep their
    /// gap below the capsule; the housing's lift is for the glass's top, which is not the person's.
    @Test(arguments: sideways, [CGFloat(0), 30])
    func sidewaysTheFirstPieceHangsTwentyPointsFromThePersonsTop(turn: AndroidTurn, lift: CGFloat) {
        #expect(TurnedHudPlacement.capsuleTop(turn: turn, lift: lift) == 20)
        #expect(TurnedHudPlacement.noticeTop(turn: turn, statsShowing: false, lift: lift) == 20)
        let belowCapsule = TurnedHudPlacement.noticeTop(turn: turn, statsShowing: true, lift: lift)
        #expect(belowCapsule == 20 + HudPlacement.capsuleHeight + HudPlacement.noticeGap)
        #expect(belowCapsule - TurnedHudPlacement.capsuleTop(turn: turn) - HudPlacement.capsuleHeight == 8)
    }

    /// The rule only brings a piece nearer: none hangs further out sideways than upright.
    @Test(arguments: sideways)
    func noPieceHangsFurtherFromThePersonsTopSidewaysThanUpright(turn: AndroidTurn) {
        #expect(TurnedHudPlacement.capsuleTop(turn: turn) <= HudPlacement.capsuleTop)
        for stats in [true, false] {
            #expect(
                TurnedHudPlacement.noticeTop(turn: turn, statsShowing: stats)
                    <= HudPlacement.noticeTop(statsShowing: stats), "stats \(stats)")
        }
    }

    @Test(arguments: AndroidTurn.allCases, [true, false])
    func theTouchFrameIsWholeUnlessANoticeHangsOverAndroidSidewaysAndThenStopsWhereTheNoticesBegin(
        turn: AndroidTurn, notice: Bool
    ) {
        let width = ClosedKeysPlacement.touchWidth(turn: turn, noticeShowing: notice)
        if turn.sideways && notice {
            #expect(width == ClosedKeysPlacement.neighbourInset)
            #expect(width <= TurnedHudPlacement.sidewaysFirstPiece, "no touch of the frame is a notice's")
            #expect(width <= TurnedHudPlacement.keysAtFoot, "nor at the column's foot")
            #expect(width > ClosedKeysPlacement.glassReach, "the keys' glass and some room round it still take touches")
        } else {
            #expect(width == ClosedKeysPlacement.size.width)
        }
    }

    @Test(arguments: [(AndroidTurn.left, BesidePrompt.Side.left), (.right, .right)])
    func aCardBesideAndroidsPromptIsAThirdOfAWideDisplayAtTheSideTheDeviceWasTurnedFrom(
        turn: AndroidTurn, side: BesidePrompt.Side
    ) {
        #expect(
            TurnedHudPlacement.besidePrompt(turn: turn, area: CGSize(width: 900, height: 400))
                == BesidePrompt(width: 280, side: side))
        #expect(
            TurnedHudPlacement.besidePrompt(turn: turn, area: CGSize(width: 660, height: 400))
                == BesidePrompt(width: 200, side: side))
    }

    /// Android's picture on an iPhone's whole screen runs past the safe area at the person's free side, and its
    /// third ends there: the card ends with it, whatever the safe area's own third is.
    @Test(arguments: [AndroidTurn.left, .right])
    func besideAPictureThatIsNotTheSafeAreaTheThirdIsThePictures(turn: AndroidTurn) throws {
        let area = CGSize(width: 778, height: 402)
        let whole = try #require(
            TurnedHudPlacement.besidePrompt(turn: turn, area: area, picture: PictureSpan(length: 874, past: 62)))
        #expect(abs(62 + ClosedKeysPlacement.neighbourInset + whole.width - 874 / 3) < 0.001)
        let extended = try #require(
            TurnedHudPlacement.besidePrompt(turn: turn, area: area, picture: PictureSpan(length: 812, past: 0)))
        #expect(abs(ClosedKeysPlacement.neighbourInset + extended.width - 812 / 3) < 0.001)
        #expect(
            TurnedHudPlacement.besidePrompt(turn: turn, area: area, picture: PictureSpan(length: 778, past: 0))
                == TurnedHudPlacement.besidePrompt(turn: turn, area: area))
    }

    /// The key bar shortens Android's picture on the whole screen, whose third is then too narrow for a card: the
    /// card keeps the least width and covers the prompt's edge, where in the middle it would cover the prompt.
    @Test(arguments: [AndroidTurn.left, .right])
    func besideAShortPictureACardKeepsTheLeastWidth(turn: AndroidTurn) {
        let place = TurnedHudPlacement.besidePrompt(
            turn: turn, area: CGSize(width: 778, height: 402), picture: PictureSpan(length: 768, past: 62))
        #expect(place?.width == TurnedHudPlacement.leastBesidePrompt)
    }

    /// An iPhone's height and what its safe area leaves out at the top and at the foot.
    private static let iPhones: [(CGFloat, CGFloat, CGFloat)] = [
        (667, 20, 0), (736, 20, 0), (812, 50, 34), (844, 47, 34), (852, 59, 34), (874, 62, 34), (896, 48, 34),
        (912, 68, 34), (926, 47, 34), (932, 59, 34), (956, 62, 34),
    ]

    /// Every picture Android has on an iPhone (the safe area, down to the bottom edge and the whole screen, each with
    /// and without the key bar): a card stands beside the prompt wherever the safe area's third holds one, and covers
    /// no more of the prompt than a card as wide as that third would.
    @Test(arguments: iPhones)
    func noPictureMakesTheCardCoverMoreOfThePrompt(height: CGFloat, top: CGFloat, foot: CGFloat) throws {
        let safe = CGRect(x: 0, y: top, width: 402, height: height - top - foot)
        let room = CGSize(width: safe.height, height: safe.width)
        let inSafeArea = TurnedHudPlacement.besidePrompt(turn: .left, area: room)
        let areas = [
            safe, CGRect(x: 0, y: top, width: 402, height: height - top),
            CGRect(x: 0, y: 0, width: 402, height: height),
        ]
        for area in areas {
            for guest in [area, KeyBar.guest(area, safeArea: safe, pad: false)] {
                let picture = PictureSpan(length: guest.height, past: safe.minY - guest.minY)
                let place = TurnedHudPlacement.besidePrompt(turn: .left, area: room, picture: picture)
                guard let inSafeArea else {
                    #expect(place == nil)
                    continue
                }
                let width = try #require(place, "no place beside \(guest)").width
                /// How far a card `width` wide reaches over the prompt, which begins at the picture's third.
                func covered(_ width: CGFloat) -> CGFloat {
                    max(0, ClosedKeysPlacement.neighbourInset + width - (picture.length / 3 - picture.past))
                }
                #expect(covered(width) <= covered(inSafeArea.width) + 0.001, "over the prompt beside \(guest)")
            }
        }
    }

    /// Android's prompt is at the foot, or in the middle, of a display Android shows upright or upside down.
    @Test(arguments: [AndroidTurn.upright, .upsideDown])
    func uprightThereIsNoPlaceBesideIt(turn: AndroidTurn) {
        #expect(TurnedHudPlacement.besidePrompt(turn: turn, area: CGSize(width: 900, height: 400)) == nil)
    }

    @Test(arguments: [AndroidTurn.left, .right])
    func aDisplayTooNarrowForACardHasNoPlaceBesideIt(turn: AndroidTurn) {
        #expect(TurnedHudPlacement.besidePrompt(turn: turn, area: CGSize(width: 659, height: 400)) == nil)
    }
}
