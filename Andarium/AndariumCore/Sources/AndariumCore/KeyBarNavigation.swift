// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Android's navigation while the key bar shows. Android's own navigation bar would sit under
/// the bar's keys and answer to touches the keys already answer, so the first time the bar
/// shows in a virtual machine Andarium switches Android to gesture navigation, and leaves it
/// there. Nothing is ever taken back: a person who later picks the buttons in Android's
/// settings keeps them.
///
/// "Already switched" is a value of ours in Android's global settings (`setting`), so a
/// snapshot, a copy, a factory reset and a crash carry the truth with Android's data and the
/// host stores nothing. One shell exchange (`command`) decides and acts from what Android
/// holds, so a reply that is lost costs nothing: the next exchange reads again.
public enum KeyBarNavigation {
    /// The value in Android's global settings that says the bar has switched this virtual
    /// machine to gesture navigation: "1" once it has, and only after the switch is confirmed.
    public static let setting = "andarium_key_bar_navigation"

    /// The overlay that selects gesture navigation.
    public static let gestural = "com.android.internal.systemui.navbar.gestural"

    /// The exchange. With the value set, nothing else happens. Without it: where gesture
    /// navigation is not in force (`cmd overlay list android` marks the enabled overlays with
    /// `[x]`; gesture navigation's sensitivity variants count) it is chosen, and the value is
    /// written only if the list then shows it in force, so that a person who had gestures
    /// already, and a switch whose reply was lost, both end with the value and nothing
    /// changed twice. The last line it prints is the value: `1` or `null`.
    public static let command: String = {
        let inForce = #"'^[[:space:]]*\[x\][[:space:]]+com\.android\.internal\.systemui\.navbar\.gestural'"#
        let list = "cmd overlay list android | grep -qE " + inForce
        let read = "settings get global " + setting
        return "[ \"$(\(read))\" = 1 ] || { \(list) || cmd overlay enable-exclusive --category \(gestural) "
            + ">/dev/null 2>&1; \(list) && settings put global \(setting) 1; }; \(read)"
    }()

    /// Whether the exchange's answer says the value stands.
    public static func isSettled(_ output: String) -> Bool {
        output.split(whereSeparator: \.isNewline).last.map { $0.trimmingCharacters(in: .whitespaces) == "1" } ?? false
    }
}
