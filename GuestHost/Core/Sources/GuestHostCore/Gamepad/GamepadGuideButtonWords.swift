// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The sentences of the Guide button notice (`GamepadGuideButtonNotice`), which
/// the applications say the same way; the name of what the controller plays in
/// is the one thing each passes in.
public nonisolated enum GamepadGuideButtonWords {
    private static var bundle: LocalizedStringResource.BundleDescription { .atURL(Bundle.module.bundleURL) }
    private static var locale: Locale { UpdateWords.applicationLocale(Bundle.main.preferredLocalizations) }

    public static var title: String {
        String(
            localized: LocalizedStringResource(
                "Your device uses the controller’s Home button", locale: locale, bundle: bundle))
    }

    /// `guest` is what the controller plays in, "Android" or "SteamOS".
    public static func detail(guest: String) -> String {
        String(
            localized: LocalizedStringResource(
                "The button won’t work in \(guest) until you change this in Settings.", locale: locale, bundle: bundle
            ))
    }
}
