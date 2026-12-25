// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Where the statistics capsule and the notices hang while Android is turned, in the person's own terms: from the
/// person's top (`HudPlacement`'s numbers) upright and upside down, and sideways, where the person's top is a glass
/// edge the closed side keys may lie along, from `ClosedKeysPlacement.neighbourInset` of that edge. The first piece
/// of the column, whichever it is, hangs there whether the keys are on that edge or not, so that it does not move
/// when they do; a piece that already hangs nearer keeps its distance.
public enum TurnedHudPlacement {
    /// The first piece's distance from the person's top while Android is sideways.
    public static let sidewaysFirstPiece = ClosedKeysPlacement.neighbourInset

    /// The room the column keeps at the person's bottom where the closed keys lie along it.
    public static let keysAtFoot = ClosedKeysPlacement.neighbourInset

    /// The least width of a card that stands beside Android's prompt; a narrower one stays where it is.
    public static let leastBesidePrompt: CGFloat = 200

    /// Where a card keeps clear of Android's own prompt. Android turned sideways shows it as a full-height panel
    /// over two thirds of the display: the person's right ones with the device turned counter-clockwise, the left
    /// ones turned clockwise. Upright and upside down the prompt is at no side and a card stays in the middle: nil.
    /// `area` is the person's safe area, the card starts `ClosedKeysPlacement.neighbourInset` from its side, and
    /// nil also where that leaves no room. The thirds are Android's picture's, `picture` where that is not the safe
    /// area. Where the picture's third is too narrow for a card and the safe area's is not, the card keeps the least
    /// width and covers the prompt's edge. The sides are the person's own, in every text direction, as the prompt's
    /// are.
    public static func besidePrompt(turn: AndroidTurn, area: CGSize, picture: PictureSpan? = nil) -> BesidePrompt? {
        let side: BesidePrompt.Side
        switch turn {
        case .left: side = .left
        case .right: side = .right
        case .upright, .upsideDown: return nil
        }
        let ofSafeArea = area.width / 3 - ClosedKeysPlacement.neighbourInset
        var width = ofSafeArea
        if let picture {
            let ofPicture = picture.length / 3 - picture.past - ClosedKeysPlacement.neighbourInset
            width = max(ofPicture, min(ofSafeArea, leastBesidePrompt))
        }
        return width >= leastBesidePrompt ? BesidePrompt(width: width, side: side) : nil
    }

    /// The capsule's distance below the person's top edge (the safe area's), for a frame that hangs `lift` above it.
    public static func capsuleTop(turn: AndroidTurn, lift: CGFloat = 0) -> CGFloat {
        turn.sideways
            ? min(HudPlacement.capsuleTop, sidewaysFirstPiece) : HudPlacement.capsuleTop(lift: lift)
    }

    /// The first notice's distance below the person's top edge: below the capsule while it shows, by the gap that
    /// separates any two pieces.
    public static func noticeTop(turn: AndroidTurn, statsShowing: Bool, lift: CGFloat = 0) -> CGFloat {
        guard turn.sideways else { return HudPlacement.noticeTop(statsShowing: statsShowing, lift: lift) }
        return statsShowing
            ? capsuleTop(turn: turn) + HudPlacement.capsuleHeight + HudPlacement.noticeGap
            : min(HudPlacement.noticeTopAlone, sidewaysFirstPiece)
    }
}

/// Android's picture along the person's width while Android is sideways, where it is not the safe area: its length
/// and how far it runs past the safe area at the side the prompt leaves free.
public struct PictureSpan: Equatable, Sendable {
    public var length: CGFloat
    public var past: CGFloat

    public init(length: CGFloat, past: CGFloat) {
        self.length = length
        self.past = past
    }
}

/// A card's place beside Android's prompt (`TurnedHudPlacement.besidePrompt`).
public struct BesidePrompt: Equatable, Sendable {
    /// A side of the person's screen.
    public enum Side: Equatable, Sendable {
        case left, right
    }

    public var width: CGFloat
    public var side: Side

    public init(width: CGFloat, side: Side) {
        self.width = width
        self.side = side
    }
}
