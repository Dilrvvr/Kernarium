// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The key bar: while VoiceOver runs, one row of large keys below Android's screen
/// stands in for the side keys. Where it is, how tall its keys are and how much of
/// the screen Android gives up for it are pure functions of the scene's safe area,
/// so that the view that draws it, the guest's rectangle and the shape Android is
/// told (`GuestEdges`) all read one rule.
///
/// ```text
///   Android's screen
///   ---------------------- 4 pt
///   Back  Home  Overview  Volume  Settings   Power     56 pt (68 on an iPad)
///   ---------------------- 12 pt
///   the home indicator's band (the safe area's foot)
/// ```
public enum KeyBar {
    /// A key of the bar. Android's bar is Back, Home, Overview, Volume, Settings and
    /// Power, left to right; Recovery's is Power, Up, Down and Settings, which are
    /// the side keys' own order and words there.
    public enum Key: String, CaseIterable, Sendable {
        case back, home, overview, volume, settings, power, up, down
    }

    /// The keys of the bar, left to right.
    public static func keys(recovery: Bool) -> [Key] {
        recovery ? [.power, .up, .down, .settings] : [.back, .home, .overview, .volume, .settings, .power]
    }

    /// Between Android's screen and the keys.
    public static let gap: CGFloat = 4
    /// Between the keys and the band the home indicator keeps: a slide that leaves
    /// the bar downward comes to no key before it reaches the band, whose edge swipe
    /// belongs to the system.
    public static let margin: CGFloat = 12
    /// Between Power and the key beside it, which is more than between the others:
    /// a slid touch does not come to rest on Power by mistake, which turns Android's
    /// screen off.
    public static let powerGap: CGFloat = 12
    /// Between two keys.
    public static let spacing: CGFloat = 4
    /// Between the bar's ends and the first and last key.
    public static let sidePadding: CGFloat = 8

    /// A key's height: 56 points on an iPhone, 68 on an iPad.
    public static func keyHeight(pad: Bool) -> CGFloat { pad ? 68 : 56 }

    /// The room the bar takes below Android's screen: the gap, the keys and the
    /// margin above the band of the home indicator.
    public static func room(pad: Bool) -> CGFloat { gap + keyHeight(pad: pad) + margin }

    /// The top of the keys, in the coordinates of `safeArea`.
    public static func keysTop(safeArea: CGRect, pad: Bool) -> CGFloat {
        safeArea.maxY - margin - keyHeight(pad: pad)
    }

    /// The bar: the keys' row, across the safe area.
    public static func frame(safeArea: CGRect, pad: Bool) -> CGRect {
        CGRect(
            x: safeArea.minX, y: keysTop(safeArea: safeArea, pad: pad), width: safeArea.width,
            height: keyHeight(pad: pad))
    }

    /// Android's screen where the bar takes its room: `area` cut so that it ends one
    /// gap above the keys. An area that ends higher is left as it is.
    public static func guest(_ area: CGRect, safeArea: CGRect, pad: Bool) -> CGRect {
        let foot = keysTop(safeArea: safeArea, pad: pad) - gap
        guard area.maxY > foot else { return area }
        var cut = area
        cut.size.height = max(0, foot - area.minY)
        return cut
    }

    /// The keys' frames in `bar`, left to right as `keys(recovery:)` lists them: the
    /// same width each, `spacing` apart, with `powerGap` between Power and its
    /// neighbour.
    public static func keyFrames(in bar: CGRect, recovery: Bool) -> [(key: Key, frame: CGRect)] {
        let keys = keys(recovery: recovery)
        let gaps = keys.indices.dropFirst().map { index -> CGFloat in
            keys[index] == .power || keys[index - 1] == .power ? powerGap : spacing
        }
        let width = (bar.width - 2 * sidePadding - gaps.reduce(0, +)) / CGFloat(keys.count)
        var x = bar.minX + sidePadding
        var frames: [(key: Key, frame: CGRect)] = []
        for (index, key) in keys.enumerated() {
            if index > 0 { x += gaps[index - 1] }
            frames.append((key, CGRect(x: x, y: bar.minY, width: width, height: bar.height)))
            x += width
        }
        return frames
    }
}
