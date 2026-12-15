// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The preview's mock guest shell, for the commands the key bar sends: Android's media volume
/// (`VolumeLevel` has the commands), which starts at 9 of 15, and its navigation overlays
/// (`KeyBarNavigation`), which start on Android's default. `-keyBarVolume unanswered` makes
/// every volume step fail as a guest that does not answer would (a read still works), and
/// `-keyBarVolume slow` makes each command take 0.4 seconds. The application has no such thing
/// (`AppModel.guestShellStandIn` is nil there).
actor PreviewGuestShell: GuestShell {
    enum Fault: String {
        case unanswered, slow
    }

    struct Refused: Error {}

    private var level: Int
    private let maximum = 15
    private let fault: Fault?
    /// The navigation overlay that is enabled, nil on Android's default.
    private var navigation: String?

    init(fault: Fault?, level: Int = 9) {
        self.fault = fault
        self.level = level
    }

    func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
        if fault == .slow { try await Task.sleep(for: .milliseconds(400)) }
        var text = ""
        for part in command.split(separator: ";").map({ $0.trimmingCharacters(in: .whitespaces) }) {
            if part.contains("adj-volume") {
                if fault == .unanswered { throw Refused() }
                level = max(0, min(maximum, level + (part.hasSuffix("RAISE") ? 1 : -1)))
            } else if part == VolumeLevel.readCommand {
                text = "volume is \(level) in range [0..\(maximum)]\n"
            } else if part == KeyBarNavigation.readCommand {
                text =
                    "android\n"
                    + ["threebutton", "twobutton", "gestural"].map { name in
                        let package = "com.android.internal.systemui.navbar." + name
                        return "[\(navigation == package ? "x" : " ")] " + package
                    }.joined(separator: "\n") + "\n"
            } else if part.hasPrefix("cmd overlay enable-exclusive --category ") {
                navigation = String(part.dropFirst("cmd overlay enable-exclusive --category ".count))
            } else if part.hasPrefix("cmd overlay disable ") {
                if navigation == String(part.dropFirst("cmd overlay disable ".count)) { navigation = nil }
            }
        }
        return GuestShellOutput(text: text, exitCode: 0)
    }
}
