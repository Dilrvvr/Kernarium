// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Android's navigation while the key bar shows. Android's own navigation bar would sit under
/// the bar's keys and answer to touches the keys already answer, so the first time the bar
/// shows in a virtual machine Andarium switches Android to gesture navigation, and leaves it
/// there. Nothing is ever taken back: a person who later picks the buttons in Android's
/// settings keeps them, and the switch is never made a second time.
///
/// "Already switched" is a value of ours in Android's global settings (`setting`), so a
/// snapshot, a copy, a factory reset and a crash carry the truth with Android's data and the
/// host stores nothing. One shell exchange (`command`) decides and acts from what Android
/// holds, so a reply that is lost costs nothing: the next exchange reads again.
public enum KeyBarNavigation {
    /// The value in Android's global settings that says the bar has switched this virtual
    /// machine to gesture navigation, or has been about to: "1", written before the switch.
    public static let setting = "andarium_key_bar_navigation"

    /// The overlay that selects gesture navigation.
    public static let gestural = "com.android.internal.systemui.navbar.gestural"

    /// The exchange. It acts only on what Android answered: a read of the value that ran and
    /// said `null`, and a list of the overlays that ran and names the gesture overlay (`cmd
    /// overlay list android` marks the enabled overlays with `[x]`; gesture navigation's
    /// sensitivity variants count). An answer that failed or is not understood changes
    /// nothing and is asked again. With gestures already in force the value is only written.
    /// Otherwise the value is written first and read back, and only then is the overlay
    /// chosen: a crash in between gives up the switch rather than risk making it twice over a
    /// person's own later choice. Only a refusal that is certain (the command failed, and the
    /// list shows gestures not in force) deletes the value again, so that the next exchange
    /// tries; a switch that may or may not have happened is never made again. The last line it
    /// prints is the value: `1` or not.
    public static let command: String = {
        let inForce = #"'^[[:space:]]*\[x\][[:space:]]+com\.android\.internal\.systemui\.navbar\.gestural'"#
        let value = "settings get global " + setting
        let record = "settings put global \(setting) 1"
        // 0: gestures in force; 1: the list ran and they are not; 2: no answer to rely on.
        let gestures =
            "g() { o=$(cmd overlay list android) || return 2; "
            + "case \"$o\" in *systemui.navbar.gestural*) ;; *) return 2;; esac; "
            + "printf '%s\\n' \"$o\" | grep -qE \(inForce); }"
        let refused = "g; [ $? = 1 ] && settings delete global \(setting)"
        let switching =
            "\(record) && [ \"$(\(value))\" = 1 ] && { cmd overlay enable-exclusive --category \(gestural) "
            + ">/dev/null 2>&1 || { \(refused); }; }"
        return "\(gestures); m=$(\(value)) && [ \"$m\" = null ] && { g; case $? in 0) \(record);; "
            + "1) \(switching);; esac; }; \(value)"
    }()

    /// Whether the exchange's answer says the value stands.
    public static func isSettled(_ output: String) -> Bool {
        output.split(whereSeparator: \.isNewline).last.map { $0.trimmingCharacters(in: .whitespaces) == "1" } ?? false
    }
}
