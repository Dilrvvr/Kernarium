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

    /// Whether Overview is sent as the key device's KEY_APPSELECT (`GuestKey.overview`) rather
    /// than through the guest's shell. The key device advertises the key, and Android takes it
    /// as APP_SWITCH only once the key device's layout in the system image carries
    /// `key 580 APP_SWITCH`; until an accepted image does, Overview goes through the shell
    /// (`input keyevent KEYCODE_APP_SWITCH`).
    public static let overviewByKey = false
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

    /// What the open text message bar takes of the window from the keys under it: its own frame `bar`, all
    /// that lies below its space, which ends at `bottom` (on top of a docked keyboard, where one is up), and
    /// an undocked keyboard where it is. All in the window's coordinates.
    public static func textBarCovers(bar: CGRect, bottom: CGFloat, keyboard: CGRect?) -> [CGRect] {
        let reach: CGFloat = 100_000
        let below = CGRect(x: -reach, y: bottom, width: 2 * reach, height: reach)
        return [bar, below] + (keyboard.map { [$0] } ?? [])
    }

    /// Whether a key at `frame` is out of sight, its centre under one of `covers`. Such a key leaves the
    /// accessibility tree.
    public static func isCovered(_ frame: CGRect, by covers: [CGRect]) -> Bool {
        covers.contains { $0.contains(CGPoint(x: frame.midX, y: frame.midY)) }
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

/// What a run keeps of the bar: once VoiceOver has run in a run, the bar's space and the
/// bar stay for the rest of it, so that Android is resized at most once, at VoiceOver's
/// first start in a run that began without it. Android's own restart inside the run keeps
/// the space (`guestRestarted`); the run's end lets it go.
public struct KeyBarRun: Equatable, Sendable {
    /// VoiceOver has run in this run.
    public private(set) var kept = false
    /// Android's navigation was asked about (`KeyBarNavigation`) since the guest last booted.
    private var asked = false

    public init() {}

    /// Whether to settle Android's navigation now (`KeyBarNavigation`): once for each boot of
    /// the guest, when the bar first shows in it. Nothing is asked of a guest that is not
    /// running, nor of Recovery, which has no Android navigation to change.
    public mutating func needsNavigation(phase: Phase, voiceOver: Bool) -> Bool {
        guard case .running(let kind) = phase, kind != .recovery, !asked,
            givesRoom(phase: phase, voiceOver: voiceOver)
        else { return false }
        asked = true
        return true
    }

    /// The exchange did not come through after its tries: the next turn of VoiceOver or of the
    /// phase asks again, so that a guest that was slow to take commands is not left on buttons
    /// for the rest of the boot.
    public mutating func navigationNotSettled() {
        asked = false
    }

    /// Android boots again inside the run: the space stays, and the guest is asked about its
    /// navigation again once it is up (the answer is one read where it was settled before).
    public mutating func guestRestarted() {
        asked = false
    }

    /// Takes in what is true now: `voiceOver` is whether VoiceOver ran at any time since the
    /// last call (the caller passes its old and new reading together, so that a stop
    /// is seen as well as a start). A run that has not begun keeps nothing, and one that
    /// ended has none.
    public mutating func note(phase: Phase, voiceOver: Bool) {
        switch phase {
        case .booting, .running: if voiceOver { kept = true }
        case .home, .failed:
            kept = false
            asked = false
        }
    }

    /// Whether Android gives up the bar's room: while VoiceOver runs, in the run that VoiceOver
    /// has run in, and on Home while it runs there, so that the size Home states for the next
    /// start is the one the run has (a failed run takes none).
    public func givesRoom(phase: Phase, voiceOver: Bool) -> Bool {
        switch phase {
        case .home: voiceOver
        case .booting, .running: voiceOver || kept
        case .failed: false
        }
    }
}
