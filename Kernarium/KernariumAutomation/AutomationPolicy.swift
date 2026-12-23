// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

/// What the host holds a command to before it presses, kept apart from XCTest
/// so that a host test runs it. `ipad-automation.py` holds the same limits.
enum AutomationPolicy {
    static let maximumKeys = 64
    static let maximumKeyPause: TimeInterval = 2
    static let maximumPlannedPauses: TimeInterval = 30
    static let maximumDoubleTapWait: TimeInterval = 60
    /// The longest one `keys` command presses, however long its sender waits.
    static let maximumPressing: TimeInterval = 60

    /// Whether `bundle` is one of our applications: under the identifier prefix
    /// the automation itself is built with, and not the automation.
    static func isOurs(_ bundle: String, automation: String) -> Bool {
        let namespace = automation.split(separator: ".").dropLast().joined(separator: ".")
        return !namespace.isEmpty && bundle.hasPrefix(namespace + ".") && bundle != automation
            && !bundle.hasSuffix(".xctrunner")
    }

    /// Whether a press hands the keyboard to the system, so that what follows
    /// would be typed into something that is not the application.
    static func leavesTheApplication(key: String, modifiers: [String]) -> Bool {
        modifiers.contains("command") && [" ", "\t", "h"].contains(key.lowercased())
    }

    /// Why these keys are not pressed at all; nil when they may be.
    static func refusal(count: Int, gap: TimeInterval, lead: TimeInterval) -> String? {
        if count < 1 || count > maximumKeys {
            return "one command presses 1 to \(maximumKeys) keys, not \(count)"
        }
        // A range holds no NaN.
        let pauses = 0...maximumKeyPause
        if !pauses.contains(gap) || !pauses.contains(lead) {
            return "gap and lead are 0 to \(Int(maximumKeyPause)) seconds"
        }
        if lead + gap * Double(count - 1) > maximumPlannedPauses {
            return "the pauses add up to more than \(Int(maximumPlannedPauses)) seconds"
        }
        return nil
    }

    /// How long a command whose sender waits `within` seconds may press.
    static func pressingTime(within: Double?) -> TimeInterval {
        guard let within, within.isFinite else { return maximumPressing }
        return min(max(within, 0), maximumPressing)
    }

    /// How far a run of presses got, and why it ended short of its keys.
    struct Pressed {
        var count = 0
        var longestGap: TimeInterval = 0
        var stopped: String?
    }

    /// Presses the keys one after another, `gap` apart. `stop` is asked right
    /// before each press and, when it says why, nothing more is pressed.
    static func press<Key>(
        _ keys: [Key],
        gap: TimeInterval,
        pause: (TimeInterval) -> Void,
        stop: () -> String?,
        send: (Key) -> Void
    ) -> Pressed {
        var done = Pressed()
        var last: Date?
        for key in keys {
            if last != nil {
                pause(gap)
            }
            if let reason = stop() {
                done.stopped = reason
                break
            }
            send(key)
            let now = Date()
            if let last {
                done.longestGap = max(done.longestGap, now.timeIntervalSince(last))
            }
            last = now
            done.count += 1
        }
        return done
    }
}
