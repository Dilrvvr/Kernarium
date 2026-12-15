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
/// first start in a run that began without it.
public struct KeyBarRun: Equatable, Sendable {
    /// VoiceOver has run in this run.
    public private(set) var kept = false
    /// Android's navigation was settled in this run: gesture navigation was chosen for the bar,
    /// or the person's choice was taken back at the start. Each happens at most once.
    private var chosen = false
    private var checked = false

    public init() {}

    /// What to do about Android's navigation now (`KeyBarNavigation`).
    public enum NavigationStep: Equatable, Sendable {
        case none
        /// The bar shows for the first time in this run: choose gesture navigation.
        case choose
        /// The run starts with no bar: take back what an earlier run's bar chose.
        case takeBack
    }

    /// The step the run takes now, once for each reason: Android's navigation changes at most
    /// once for the bar in a run (and the start's take-back is the earlier run's, not this one's).
    /// Nothing is asked of a guest that is not running, nor of Recovery, which has no Android
    /// navigation to change.
    public mutating func navigationStep(phase: Phase, voiceOver: Bool) -> NavigationStep {
        guard case .running(let kind) = phase, kind != .recovery else { return .none }
        if givesRoom(phase: phase, voiceOver: voiceOver) {
            guard !chosen else { return .none }
            chosen = true
            checked = true
            return .choose
        }
        guard !checked else { return .none }
        checked = true
        return .takeBack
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
            chosen = false
            checked = false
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
