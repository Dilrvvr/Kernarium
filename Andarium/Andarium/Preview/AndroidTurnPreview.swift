// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The preview's turn of Android's screen, which the live run gets from Android itself (`AndroidTurnWatch`):
/// `-androidTurn left|right|down` holds the mock turned from the start, and `-androidTurnAfter <ms>` turns it
/// that long after the screen is up.
@MainActor
enum AndroidTurnPreview {
    static var turn: AndroidTurn? {
        switch UserDefaults.standard.string(forKey: "androidTurn") {
        case "left": .left
        case "right": .right
        case "down": .upsideDown
        default: nil
        }
    }

    static func apply(to model: AppModel) {
        guard let turn else { return }
        if let milliseconds = UserDefaults.standard.string(forKey: "androidTurnAfter").flatMap({ Int($0) }) {
            Task { @MainActor in
                try? await Task.sleep(for: .milliseconds(milliseconds))
                model.androidTurned(to: turn)
            }
        } else {
            model.androidTurned(to: turn)
        }
    }
}
