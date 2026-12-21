// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Text that leaves the device in a bug report, with the application's own
/// container paths taken out: they identify this install of the application.
public enum DiagnosticRedaction {
    /// `text` with every path in `containers` replaced by `<container>`, and
    /// any other path that names an application container by its identifier
    /// replaced the same way.
    public static func redact(_ text: String, containers: [String]) -> String {
        var result = text
        for container in containers.filter({ $0.count > 1 }).sorted(by: { $0.count > $1.count }) {
            result = result.replacingOccurrences(of: container, with: "<container>")
            // /private/var and /var name the same directory.
            if container.hasPrefix("/private/var/") {
                result = result.replacingOccurrences(
                    of: String(container.dropFirst("/private".count)), with: "<container>")
            }
        }
        let identified = #"(/private)?/var/[^\s"']*?[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}"#
        result = result.replacingOccurrences(of: identified, with: "<container>", options: .regularExpression)
        // An iPad app on a Mac lives under the person's home directory.
        return result.replacingOccurrences(
            of: #"/Users/[^/\s"']+"#, with: "/Users/<user>", options: .regularExpression)
    }
}
