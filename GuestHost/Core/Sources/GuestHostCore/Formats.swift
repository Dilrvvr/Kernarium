// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Display text. Every size an application shows is binary, in the IEC
/// units KiB, MiB and GiB: the host's free space, the guest's storage and
/// memory, the system and an installed package. One formatter states them all.
///
/// A fraction a person reads takes the decimal separator of `language`, the
/// language the application is shown in and not the region's; its digits and
/// units are the same in every language. A log or a report states nil and
/// keeps ".".
public enum Formats {
    private static let units = ["B", "KiB", "MiB", "GiB", "TiB"]

    public static var appLanguage: String { Bundle.main.preferredLocalizations.first ?? "en" }

    /// A size in bytes, as "480 MiB", "5.4 GiB" or "118 GiB".
    public static func size(bytes: UInt64, in language: String? = appLanguage) -> String {
        size(Double(bytes), unit: 0, in: language)
    }

    /// A size in mebibytes, as "512 MiB" or "1.25 GiB".
    public static func size(mib: Int, in language: String? = appLanguage) -> String {
        size(Double(mib), unit: 2, in: language)
    }

    /// A size in whole gibibytes, as "8 GiB".
    public static func size(gib: Int, in language: String? = appLanguage) -> String {
        size(Double(gib), unit: 3, in: language)
    }

    /// A processor count and its noun: "1 vCPU", "6 vCPUs".
    public static func vcpus(_ count: Int) -> String { "\(count) \(count == 1 ? "vCPU" : "vCPUs")" }

    /// The count of gibibytes in `mib`, without its unit: the labels of a
    /// ruler whose row states the unit.
    public static func gibibytes(mib: Int, in language: String? = appLanguage) -> String {
        separated(number(Double(mib) / 1024), in: language)
    }

    /// A value in `units[unit]`, moved up a unit once it reaches 1024 of
    /// the one it is in, and in three significant digits.
    private static func size(_ value: Double, unit: Int, in language: String?) -> String {
        var value = max(value, 0)
        var unit = unit
        while unit < units.count - 1, (Double(number(value)) ?? value) >= 1024 {
            value /= 1024
            unit += 1
        }
        return separated(number(value), in: language) + " " + units[unit]
    }

    /// Three significant digits, without trailing zeros: "1.25", "12.6", "118".
    private static func number(_ value: Double) -> String {
        let places = value < 10 ? 2 : value < 100 ? 1 : 0
        var text = String(format: "%.\(places)f", value)
        if places > 0 {
            while text.hasSuffix("0") { text.removeLast() }
            if text.hasSuffix(".") { text.removeLast() }
        }
        return text
    }

    /// `figure`, written with ".", as `language` writes it with Latin digits.
    private static func separated(_ figure: String, in language: String?) -> String {
        guard let language,
            let separator = Locale(identifier: language + "@numbers=latn").decimalSeparator
        else { return figure }
        return figure.replacingOccurrences(of: ".", with: separator)
    }

    public static func elapsed(_ seconds: Int) -> String {
        String(format: "%d:%02d", seconds / 60, seconds % 60)
    }
}
