// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

// Where the side keys are on the frame they keep to (`SessionPlan.keysFrame`,
// or the safe area on a display that does not fold): one place for the view
// that draws them and the tests that pin them against the display. Every
// rectangle is in the coordinates of a frame of the size given. `clearance` is
// how far below the top of the frame the keys keep (`SessionPlan.keysClearance`);
// zero places them as they are on an iPhone.

/// The closed keys: a slim pair of glass keys on the frame's edge.
public enum ClosedKeysPlacement {
    /// The keys' touch frame: the glass and the room round it.
    public static let size = CGSize(width: 36, height: 124)
    /// The room between the glass and the edge the keys are on.
    public static let edgeInset: CGFloat = 3
    /// The width of the keys' glass.
    public static let glassWidth: CGFloat = 9
    /// How far the keys' glass reaches from the edge they are on.
    public static let glassReach = edgeInset + glassWidth
    /// How far from that edge a view that keeps clear of the keys starts: the glass's reach and 8 points of room.
    /// The touch frame reaches further, so a view this close to the keys lies partly under it.
    public static let neighbourInset = glassReach + 8
    /// The least distance of the touch frame's centre from the foot of the
    /// frame, and from its top below the clearance.
    public static let verticalKeep: CGFloat = 70
    /// How far down the frame the keys start.
    public static let initialFraction: CGFloat = 0.32

    /// How wide the touch frame is: all of `size.width`, or only `neighbourInset` while Android is sideways and a
    /// notice is up. The notices' column starts and ends that far from the glass's edges (`TurnedHudPlacement`),
    /// so the keys then take no touch from a card's button, its close or the Paste control, which the
    /// whole frame would, wherever along the edge the keys lie.
    public static func touchWidth(turn: AndroidTurn, noticeShowing: Bool) -> CGFloat {
        turn.sideways && noticeShowing ? neighbourInset : size.width
    }

    /// The fractions of the frame's height a drag or VoiceOver's moves take the
    /// keys between. Where the frame asks a clearance the keys never rest
    /// above what it leaves them, so that a finger and the keys stay together.
    public static func fractions(inHeight height: CGFloat, clearance: CGFloat = 0) -> ClosedRange<CGFloat> {
        guard height > 0, clearance > 0 else { return 0.1...0.9 }
        return min(0.9, max(0.1, (clearance + verticalKeep) / height))...0.9
    }

    /// The touch frame: on the leading or the trailing edge, `fraction` of the
    /// way down, kept `verticalKeep` from the foot and from the top below the
    /// clearance.
    public static func frame(in area: CGSize, leading: Bool, fraction: CGFloat, clearance: CGFloat = 0) -> CGRect {
        let centreY = min(max(clearance + verticalKeep, area.height * fraction), area.height - verticalKeep)
        let x = leading ? 0 : area.width - size.width
        return CGRect(x: x, y: centreY - size.height / 2, width: size.width, height: size.height)
    }
}

/// The open keys: Power and the volume rocker, and Settings. In Android
/// Settings and Back and Home are a second column beside them; in Recovery,
/// which has neither Back nor Home, Settings is the fourth key of the same
/// column, as it is on the cover's rail.
public enum OpenKeysPlacement {
    public static let keyWidth: CGFloat = 52
    public static let keyHeight: CGFloat = 62
    public static let rowGap: CGFloat = 10
    public static let columnGap: CGFloat = 8
    /// The room between the group and the edge.
    public static let edgeGap: CGFloat = 8

    /// The group: in Recovery one column of Power, the rocker (two keys) and
    /// Settings; in Android the column of Power and the rocker, and a second
    /// column of Settings and Back and Home beside it.
    public static func size(recovery: Bool) -> CGSize {
        recovery
            ? CGSize(width: keyWidth, height: keyHeight * 4 + rowGap * 2)
            : CGSize(width: keyWidth * 2 + columnGap, height: keyHeight * 3 + rowGap)
    }

    /// The least distance of the group's centre from the foot of the frame, and
    /// from its top below the clearance: half the group's height and 20
    /// points, which keeps the whole group that far (118 in Android, 154 in
    /// Recovery).
    public static func verticalKeep(recovery: Bool) -> CGFloat {
        size(recovery: recovery).height / 2 + 20
    }

    public static func frame(
        in area: CGSize, leading: Bool, recovery: Bool, fraction: CGFloat, clearance: CGFloat = 0
    ) -> CGRect {
        let size = size(recovery: recovery)
        let keep = verticalKeep(recovery: recovery)
        let lowest = clearance + keep
        let centreY = min(max(lowest, area.height * fraction), max(lowest, area.height - keep))
        let x = leading ? edgeGap : area.width - edgeGap - size.width
        return CGRect(x: x, y: centreY - size.height / 2, width: size.width, height: size.height)
    }
}
