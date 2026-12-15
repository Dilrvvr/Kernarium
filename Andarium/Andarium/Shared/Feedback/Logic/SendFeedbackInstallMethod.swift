// SPDX-License-Identifier: GPL-2.0-or-later

#if FEEDBACK_MAIL

import Foundation

/// How the person installed Andarium, as the sheet's picker offers it. The
/// receiver reads it in the mail's information block to tell what a problem
/// has in common with others. A tool is named as it is called, in every
/// language; the choice is the person's word and optional: nothing chosen is
/// no method, and Send never waits for one.
nonisolated enum SendFeedbackInstallMethod: String, CaseIterable, Sendable {
    // The order is the picker's.
    case altStore, sideStore, liveContainer, feather, plumeImpactor, sideloadly
    /// Built from source, by the person who runs it.
    case xcode
    /// Any other way, or none of these tools.
    case other

    /// The tool's name as the mail says it: English and the same whatever the
    /// interface language, as the rest of the block is.
    var name: String {
        switch self {
        case .altStore: "AltStore"
        case .sideStore: "SideStore"
        case .liveContainer: "LiveContainer"
        case .feather: "Feather"
        case .plumeImpactor: "Plume Impactor"
        case .sideloadly: "Sideloadly"
        case .xcode: "Xcode"
        case .other: "Other"
        }
    }

    /// The information block's line, "Installed with: SideStore"; nothing
    /// chosen says "not stated". A build that states its own channel
    /// (`SendFeedbackInstallChannel`) says that one, whatever was chosen.
    static func line(for method: SendFeedbackInstallMethod?, channel: String? = nil) -> String {
        "Installed with: \(channel ?? method?.name ?? "not stated")"
    }
}

/// The install source a distribution states itself. A build of one reports it
/// in every mail in place of the person's choice and does not ask, so a choice
/// kept by another build never reaches the mail. It is English and the same
/// whatever the interface language, as the rest of the block is.
nonisolated enum SendFeedbackInstallChannel {
    /// The AltStore configuration's.
    static let altStorePAL = "AltStore PAL"
}

/// The last tool the person chose, kept on the device so the next sheet offers
/// it again. Only a choice is stored: "not chosen" stores nothing, and a value
/// that names no tool of this list reads as not chosen. It lives in the
/// application's defaults like the other preferences, so deleting the
/// application or its data forgets it.
nonisolated struct SendFeedbackInstallPreference {
    /// The stored value's key in the defaults database.
    static let key = "andarium.feedbackInstallMethod"

    private let defaults: UserDefaults

    init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
    }

    /// The last choice kept; nil until one is.
    var method: SendFeedbackInstallMethod? {
        defaults.string(forKey: Self.key).flatMap(SendFeedbackInstallMethod.init(rawValue:))
    }

    func keep(_ method: SendFeedbackInstallMethod?) {
        if let method {
            defaults.set(method.rawValue, forKey: Self.key)
        } else {
            defaults.removeObject(forKey: Self.key)
        }
    }
}

#endif
