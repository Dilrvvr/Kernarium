// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The Display sheet's "Wide colour": whether the next Android start asks for
/// the Display P3 gamut, at ten bits. On is the default: a person who never
/// opens the sheet has it wherever it is available. The choice lasts across
/// launches. A display's gamut is fixed at the start, so a change applies
/// when Android next starts.
public struct WideColourPreference {
    /// The stored value's key in the defaults database; a missing value is the
    /// default, on.
    public static let key = "andarium.wideColour"

    private let defaults: UserDefaults

    public init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
    }

    /// The last value kept; on until one is.
    public var isOn: Bool { defaults.object(forKey: Self.key) as? Bool ?? true }

    public func keep(_ on: Bool) {
        defaults.set(on, forKey: Self.key)
    }

    /// How a launch begins.
    public struct Launch: Equatable, Sendable {
        /// Whether the setting is on from the start.
        public var isOn: Bool
        /// Whether what the person sets from here on is kept. A harness's
        /// launch decides for its run alone, so what the person chose stays.
        public var keepsChanges: Bool
    }

    /// The start of a launch. One that states the value starts as stated. Any
    /// other harness launch starts with the default, so that a measured run
    /// does not inherit the person's choice; only a launch of the person's own
    /// restores the kept value.
    public func launch(automated: Bool, stated: Bool? = nil) -> Launch {
        if let stated { return Launch(isOn: stated, keepsChanges: false) }
        return automated ? Launch(isOn: true, keepsChanges: false) : Launch(isOn: isOn, keepsChanges: true)
    }
}

/// What the wide-colour setting asks of the boot, from the release, the screen
/// and the choice. The runtime decides once, at the start, whether a run has
/// wide colour (`KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR`) against the boot
/// view's own screen; these are the conditions the offer and the request go
/// by, the same ones the runtime checks.
public enum WideColour {
    /// Whether this version of the application offers wide colour. While it
    /// does not, the sheet shows no switch, no start asks for it, and a choice
    /// an earlier version stored stays as it is.
    public static let isOffered = false

    /// Why the switch cannot be changed, in the order the sheet judges them:
    /// the first that holds is the one it says.
    public enum Unavailable: Equatable, Sendable, CaseIterable {
        /// This version of the application does not offer it (`isOffered`);
        /// the sheet shows no switch.
        case version
        /// The iPad app runs on a Mac or a Vision Pro, which draws no wide
        /// colour for it; the sheet shows no switch there, as it shows no
        /// 120 Hz.
        case host
        /// The iOS Simulator does not offer wide colour.
        case simulator
        /// The installed Android release does not name the capability
        /// (`ReleaseBootOptions.wideColour`).
        case release
        /// The screen the window is on shows standard colours only.
        case screen
    }

    /// What keeps the switch from being changed, nil where it can be. The
    /// stored choice is never changed by it: a person who moves between
    /// screens keeps the choice for the screen that can show it.
    public static func unavailable(
        versionOffersIt: Bool, releaseNamesIt: Bool, screenShowsDisplayP3: Bool, isSimulator: Bool,
        isMacOrVision: Bool = false
    ) -> Unavailable? {
        if !versionOffersIt { return .version }
        if isMacOrVision { return .host }
        if isSimulator { return .simulator }
        if !releaseNamesIt { return .release }
        if !screenShowsDisplayP3 { return .screen }
        return nil
    }

    /// Whether the start asks for wide colour: the setting is on and the offer
    /// holds. The run asks once whatever it starts in; each boot's mark says
    /// whether that boot has it, and a recovery boot never does
    /// (`kernarium::hostfeatures::forBoot`). A device that cannot never asks,
    /// whatever a launch states.
    public static func asksAtBoot(
        isOn: Bool, versionOffersIt: Bool, releaseNamesIt: Bool, screenShowsDisplayP3: Bool, isSimulator: Bool,
        isMacOrVision: Bool = false
    ) -> Bool {
        isOn
            && unavailable(
                versionOffersIt: versionOffersIt, releaseNamesIt: releaseNamesIt,
                screenShowsDisplayP3: screenShowsDisplayP3, isSimulator: isSimulator, isMacOrVision: isMacOrVision)
                == nil
    }
}
