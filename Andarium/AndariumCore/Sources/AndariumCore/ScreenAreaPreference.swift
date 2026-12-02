// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Home's "Screen area": how much of the display Android is given, one value
/// per install for every display.
///
/// What the guest gets from a value depends on the display and the release
/// (`inForce(on:releaseHasHelper:)`); the value itself is only the person's
/// choice and is never rewritten by what it turns into.
public enum ScreenArea: String, CaseIterable, Equatable, Sendable {
    /// Option 1, "Safe area": clear of the housing, the corners and the strip
    /// the home indicator keeps.
    case safeArea
    /// Option 2, "Extend to bottom": the safe area carried down to the bottom
    /// edge, every other inset kept. Android is told the strip and the
    /// corners the guest meets, never a housing.
    case bottom
    /// Option 3, "Whole screen": every edge, with the housing, the strip and
    /// the corners told to Android.
    case whole
}

/// What a display has to show of the choices. A display with a housing (an
/// island or notch iPhone, the folding phone's cover) has all three; a display
/// without one (an iPad, the folding phone's inner display) has two.
public enum ScreenAreaDisplay: Equatable, Sendable {
    case withHousing, withoutHousing
}

extension ScreenArea {
    /// The option the guest runs with on `display`, for a release that carries
    /// the helper (`display_edges` of 1 or more) or not. Nothing is rewritten
    /// by it: a stored `whole` returns to option 3 when the release gains the
    /// helper.
    /// - `safeArea` is option 1 and `bottom` option 2 everywhere.
    /// - `whole` is option 3 on a display with a housing and the helper to
    ///   tell it; option 2 without the helper, and on a display with no
    ///   housing, where the whole screen is option 2's area on any release.
    public func inForce(on display: ScreenAreaDisplay, releaseHasHelper: Bool) -> ScreenArea {
        switch self {
        case .safeArea, .bottom: self
        case .whole: display == .withHousing && releaseHasHelper ? .whole : .bottom
        }
    }

    /// The choices Home lists for `display`, in order.
    public static func choices(on display: ScreenAreaDisplay) -> [ScreenArea] {
        switch display {
        case .withHousing: [.safeArea, .bottom, .whole]
        case .withoutHousing: [.safeArea, .whole]
        }
    }

    /// The choice that is ticked for this stored value on `display`: the
    /// choice in force on a display with a housing, and on a display without
    /// one the whole screen for any value that extends the area. A choice
    /// that is not listed is only projected here, never rewritten.
    public func ticked(on display: ScreenAreaDisplay, releaseHasHelper: Bool) -> ScreenArea {
        switch display {
        case .withHousing: inForce(on: display, releaseHasHelper: releaseHasHelper)
        case .withoutHousing: self == .safeArea ? .safeArea : .whole
        }
    }

    /// Whether `choice` can be picked now: the whole screen of a display with
    /// a housing waits for a release that carries the helper to tell it.
    public static func isAvailable(_ choice: ScreenArea, on display: ScreenAreaDisplay, releaseHasHelper: Bool) -> Bool {
        choice != .whole || display == .withoutHousing || releaseHasHelper
    }

    /// What saving the sheet stores when `picked` is ticked and `opened` was
    /// ticked when the sheet opened: nothing where the tick did not change,
    /// so that a value the display only projects (a stored `bottom` shown as
    /// the whole screen) stays as it is until another row is saved.
    public static func stored(picked: ScreenArea, opened: ScreenArea) -> ScreenArea? {
        picked == opened ? nil : picked
    }
}

/// The stored "Screen area".
public struct ScreenAreaPreference {
    /// The stored value's key in the defaults database: a string, the raw
    /// value of a `ScreenArea`.
    public static let key = "andarium.screenArea"
    /// The key of the earlier switch, a Boolean, read once at launch to carry
    /// an install's choice over (`migrate()`) and then removed.
    public static let legacyKey = "andarium.wholeInnerDisplay"

    /// What a fresh install and an update that stored nothing start with: the
    /// one place the default is set. The model, the plans and the stored value
    /// all read it.
    public static let defaultArea = ScreenArea.whole

    private let defaults: UserDefaults

    public init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
    }

    /// The last value kept; `defaultArea` until one is, and where the stored
    /// string is none of the values (a value restored from elsewhere).
    public var area: ScreenArea {
        defaults.string(forKey: Self.key).flatMap(ScreenArea.init(rawValue:)) ?? Self.defaultArea
    }

    public func keep(_ area: ScreenArea) {
        defaults.set(area.rawValue, forKey: Self.key)
    }

    /// Carries the earlier switch over, once, where the new key is absent: a
    /// switch that was off stores `safeArea`, so that it never becomes the
    /// default; one that was on, or never stored, stores nothing, because the
    /// default gives the inner display the whole screen, as the switch did
    /// when on. The earlier key is removed either way.
    public func migrate() {
        guard defaults.object(forKey: Self.legacyKey) != nil else { return }
        if defaults.object(forKey: Self.key) == nil, defaults.object(forKey: Self.legacyKey) as? Bool == false {
            keep(.safeArea)
        }
        defaults.removeObject(forKey: Self.legacyKey)
    }

    /// How a launch begins.
    public struct Launch: Equatable, Sendable {
        /// The value the run starts with.
        public var area: ScreenArea
        /// Whether what the person sets from here on is kept. A harness's
        /// launch decides for its run alone, so what the person chose stays.
        public var keepsChanges: Bool
    }

    /// The start of a launch. A launch that carries any launch setting is a
    /// harness's and starts with the default, touching nothing stored, so that
    /// a run does not inherit the person's choice; only a launch with none
    /// carries the earlier switch over and restores the kept value.
    public func launch(automated: Bool) -> Launch {
        if automated { return Launch(area: Self.defaultArea, keepsChanges: false) }
        migrate()
        return Launch(area: area, keepsChanges: true)
    }
}
