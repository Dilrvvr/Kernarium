// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

nonisolated enum SpeechClock {
    private static let origin = SuspendingClock.now

    static func now() -> TimeInterval {
        let elapsed = origin.duration(to: .now).components
        return Double(elapsed.seconds) + Double(elapsed.attoseconds) / 1e18
    }
}
