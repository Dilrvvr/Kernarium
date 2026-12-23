// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

/// What the host holds a command to before it presses and answers it by, kept
/// apart from XCTest so that a host test runs it. `ipad-automation.py` holds
/// the same limits.
enum AutomationPolicy {
    static let maximumKeys = 64
    static let maximumKeyPause: TimeInterval = 2
    static let maximumPlannedPauses: TimeInterval = 30
    static let maximumDoubleTapWait: TimeInterval = 60
    /// The longest one `keys` command presses, however long its sender waits.
    static let maximumPressing: TimeInterval = 60

    /// The bound of a command whose sender names none, and the longest one.
    static let defaultBound: TimeInterval = 120
    static let maximumBound: TimeInterval = 86400

    /// The operations that synthesize an event. Before one, XCTest looks for
    /// an interruption, an alert or a modal card, and answers what it finds by
    /// tapping its cancel or first button.
    static let eventOperations: Set<String> = ["tap", "double-tap", "drag", "type", "key", "keys"]

    /// Makes every application of `type` say that it handles no interruptions,
    /// so that XCTest answers no alert and no card. False when `type` has no
    /// such private property: nothing that synthesizes an event is run then.
    static func refuseInterruptionHandling(
        by type: AnyClass, property: String = "doesNotHandleUIInterruptions"
    ) -> Bool {
        guard let getter = class_getInstanceMethod(type, NSSelectorFromString(property)) else {
            return false
        }
        let always: @convention(block) (AnyObject) -> Bool = { _ in true }
        method_setImplementation(getter, imp_implementationWithBlock(always))
        return true
    }

    /// Why `operation` is not run at all: nil when nothing says so.
    static func eventRefusal(operation: String, interruptionsRefused: Bool) -> String? {
        if !interruptionsRefused && eventOperations.contains(operation) {
            return "nothing was sent: this XCTest cannot be told to answer no alert"
        }
        return nil
    }

    /// Where VoiceOver shows dialogs of its own.
    static let settings = "com.apple.Preferences"

    /// The button of one of VoiceOver's own dialogs that a double tap in
    /// Settings may activate: nil for every other dialog. A dialog is known by
    /// its title, which names VoiceOver, and by its buttons, never by their
    /// places: the help shown at switch-on (one button), the question at
    /// switch-off, and the request to send notifications, which is only ever
    /// declined.
    static func voiceOverButton(title: String, buttons: [String]) -> String? {
        guard title.contains("VoiceOver") || title.contains("旁白") else { return nil }
        let known: [(buttons: Set<String>, answer: String)] = [
            (["OK"], "OK"), (["好"], "好"),
            (["Cancel", "OK"], "OK"), (["取消", "好"], "好"),
            (["Don’t Allow", "Allow"], "Don’t Allow"), (["Don't Allow", "Allow"], "Don't Allow"),
            (["不允许", "允许"], "不允许"),
        ]
        guard Set(buttons).count == buttons.count else { return nil }
        return known.first { $0.buttons == Set(buttons) }?.answer
    }

    /// The seconds within which a command whose sender waits `within` of them
    /// is answered.
    static func answerBound(within: Double?) -> TimeInterval {
        guard let within, within.isFinite, within > 0 else { return defaultBound }
        return min(within, maximumBound)
    }

    /// Everything asked before a press. `over` (given up, out of time) and
    /// `front` are answered at once; `obstacle` looks into the interfaces,
    /// which can take long, so the other two are asked again after it.
    static func beforePress(
        over: () -> String?, front: () -> String?, obstacle: () -> String?
    ) -> String? {
        over() ?? front() ?? obstacle() ?? over() ?? front()
    }

    /// Whether `bundle` is one of our applications: under the identifier prefix
    /// the automation itself is built with, and not the automation.
    static func isOurs(_ bundle: String, automation: String) -> Bool {
        let namespace = automation.split(separator: ".").dropLast().joined(separator: ".")
        return !namespace.isEmpty && bundle.hasPrefix(namespace + ".") && !bundle.hasSuffix(".")
            && bundle != automation && !bundle.hasSuffix(".xctrunner")
    }

    /// Whether a press is the system's and not the application's: command-space,
    /// command-tab and command-h hand it the keyboard, command-option-d shows
    /// the Dock over the application, and command-shift-3 and -4 take a picture
    /// of the screen.
    static func leavesTheApplication(key: String, modifiers: [String]) -> Bool {
        guard modifiers.contains("command") else { return false }
        let key = key.lowercased()
        return [" ", "\t", "h"].contains(key)
            || modifiers.contains("option") && key == "d"
            || modifiers.contains("shift") && ["3", "4", "#", "$"].contains(key)
    }

    /// What in the application or of the system would take the keys and the
    /// touches, or must not be typed into: nil when nothing does. Each is asked
    /// only when the ones before it said no.
    static func obstacle(
        appSecureField: () -> Bool,
        systemAlert: () -> Bool,
        systemSheet: () -> Bool,
        systemSecureField: () -> Bool
    ) -> String? {
        if appSecureField() { return "the application shows a password field" }
        if systemAlert() { return "a system alert is in front" }
        if systemSheet() { return "a system sheet is in front" }
        if systemSecureField() { return "the system shows a password field" }
        return nil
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
    /// before each press and, when it says why, nothing more is pressed. `left`
    /// is asked right after each and says why the application is no longer in
    /// front: that press is not counted, as what received it is not known, and
    /// the reason says so. `counted` hears of each that is.
    static func press<Key>(
        _ keys: [Key],
        gap: TimeInterval,
        pause: (TimeInterval) -> Void,
        stop: () -> String?,
        send: (Key) -> Void,
        left: () -> String? = { nil },
        counted: (Int) -> Void = { _ in }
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
            if let reason = left() {
                done.stopped =
                    "\(reason); the key on its way then is not counted and may have "
                    + "reached the other application"
                break
            }
            let now = Date()
            if let last {
                done.longestGap = max(done.longestGap, now.timeIntervalSince(last))
            }
            last = now
            done.count += 1
            counted(done.count)
        }
        return done
    }
}

/// The command the host runs, what it is to be answered by, and who answers.
/// The host runs commands one at a time on its main thread, where XCTest can
/// keep one far past any bound: it retries a query of an application that is
/// no longer in front for minutes, and no call of it takes a time of its own.
/// Another thread then answers in the host's place, and what comes of the
/// command later is dropped. Nothing is ended for it.
final class AutomationAnswers: @unchecked Sendable {
    private struct Running {
        let id: String
        let op: String
        let arrival: Date
        let bound: TimeInterval
        var answered = false
        var keys: (count: Int, total: Int)?
    }

    private let lock = NSLock()
    private var running: Running?
    /// When a command that waits behind the running one was first seen.
    private var arrivals: [String: Date] = [:]
    private var stopAsked = false

    /// Whether `stop` was answered while another command ran: the host ends
    /// when that one returns.
    var stopping: Bool { lock.withLock { stopAsked } }

    var busy: Bool { lock.withLock { running != nil } }

    /// The host takes `id` up. It returns when the command is to be answered.
    func begin(id: String, op: String, within: Double?, now: Date) -> Date {
        lock.withLock {
            let arrival = arrivals.removeValue(forKey: id) ?? now
            let bound = AutomationPolicy.answerBound(within: within)
            running = Running(id: id, op: op, arrival: arrival, bound: bound)
            return arrival.addingTimeInterval(bound)
        }
    }

    /// The running command has pressed `count` of its `total` keys.
    func pressed(_ count: Int, of total: Int) {
        lock.withLock { running?.keys = (count, total) }
    }

    /// The answer of the running command once it is past its bound, one time.
    func overdue(now: Date) -> (id: String, result: [String: Any])? {
        lock.withLock {
            guard var command = running, !command.answered,
                now >= command.arrival.addingTimeInterval(command.bound)
            else { return nil }
            command.answered = true
            running = command
            let waited = "XCTest did not return within \(Int(command.bound)) s and the host still waits for it"
            var result: [String: Any] = ["ok": false]
            if let keys = command.keys {
                result["pressed"] = keys.count
                result["error"] = "stopped after \(keys.count) of \(keys.total) keys: \(waited)"
            } else {
                result["error"] = "\(waited): whether \(command.op) took effect is not known"
            }
            return (command.id, result)
        }
    }

    /// The running command has returned: whether its result is still to be
    /// written.
    func end() -> Bool {
        lock.withLock {
            defer { running = nil }
            return running?.answered != true
        }
    }

    /// What to answer a command that waits while another runs, if anything:
    /// `ping` and `stop` at once, any other once its own bound has passed. A
    /// command answered here is not run.
    func waiting(id: String, op: String, within: Double?, now: Date) -> [String: Any]? {
        lock.withLock {
            guard let command = running, command.id != id else { return nil }
            let arrival = arrivals[id] ?? now
            arrivals[id] = arrival
            if op == "ping" || op == "stop" {
                stopAsked = stopAsked || op == "stop"
                arrivals[id] = nil
                return ["ok": true, "busy": command.op]
            }
            guard now >= arrival.addingTimeInterval(AutomationPolicy.answerBound(within: within))
            else { return nil }
            arrivals[id] = nil
            return ["ok": false, "error": "not run: the host was still busy with \(command.op)"]
        }
    }
}
