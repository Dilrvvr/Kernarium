// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The preview's mock guest shell, for the commands the key bar sends: Android's media volume
/// (`VolumeLevel` has the commands), which starts at 9 of 15, and the navigation exchange
/// (`KeyBarNavigation`), which it answers as Android does once it has switched. `-keyBarVolume unanswered` makes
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

    init(fault: Fault?, level: Int = 9) {
        self.fault = fault
        self.level = level
    }

    func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
        if fault == .slow { try await Task.sleep(for: .milliseconds(400)) }
        var text = ""
        if command == KeyBarNavigation.command { return GuestShellOutput(text: "1\n", exitCode: 0) }
        for part in command.split(separator: ";").map({ $0.trimmingCharacters(in: .whitespaces) }) {
            if part.contains("adj-volume") {
                if fault == .unanswered { throw Refused() }
                level = max(0, min(maximum, level + (part.hasSuffix("RAISE") ? 1 : -1)))
            } else if part == VolumeLevel.readCommand {
                text = "volume is \(level) in range [0..\(maximum)]\n"
            }
        }
        return GuestShellOutput(text: text, exitCode: 0)
    }
}
