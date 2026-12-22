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

    /// The width of a card that keeps clear of Android's own prompt, a full-height panel over the right two
    /// thirds of a display that is wider than it is tall: nil where the display is not, or leaves no room.
    /// `area` is the person's safe area, and the card starts `ClosedKeysPlacement.neighbourInset` from its side.
    public static func besidePromptWidth(area: CGSize) -> CGFloat? {
        guard area.width > area.height else { return nil }
        let width = area.width / 3 - ClosedKeysPlacement.neighbourInset
        return width >= leastBesidePrompt ? width : nil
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
