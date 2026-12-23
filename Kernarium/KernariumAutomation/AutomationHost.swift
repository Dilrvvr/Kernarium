// SPDX-License-Identifier: GPL-2.0-or-later
import UIKit
import XCTest

/// A long-lived UI automation host for a connected device.
///
/// Each XCTest session that turns UI automation on can make the device ask
/// for the owner's passcode or biometrics. This test keeps one session alive
/// and executes commands a Mac places in the runner's data container, so one
/// approval serves many unattended commands. `Kernarium/scripts/ipad-automation.py`
/// starts it, sends the commands, and reads the results.
///
/// The channel lives under `Documents/automation` in the runner's container:
///
/// - `inbox/<id>.json` holds a command. The host acts on it only once
///   `inbox/<id>.ready` also exists, and waits while the command does not
///   parse yet, so a command copied together with its marker is never read
///   half written.
/// - `outbox/<id>.json` receives the result, and `outbox/<id>.png` a screenshot.
/// - `state.json` is a heartbeat, rewritten every two seconds from a
///   background queue, so a command that blocks the main thread still shows
///   the host alive and names the command it is running.
///
/// The test is skipped unless `KERNARIUM_AUTOMATION_HOST=1`.
final class AutomationHost: XCTestCase {
    private static let heartbeatInterval: TimeInterval = 2
    private static let pollInterval: TimeInterval = 0.1
    private static let outboxRetention: TimeInterval = 3600

    /// Failures XCTest raises inside a command, such as a tap on an element
    /// that vanished, become the command's error instead of ending the host.
    private let issues = IssueSink()

    override func setUpWithError() throws {
        continueAfterFailure = true
    }

    override func record(_ issue: XCTIssue) {
        if !issues.capture(issue.compactDescription) {
            super.record(issue)
        }
    }

    @MainActor
    func testServe() throws {
        let environment = ProcessInfo.processInfo.environment
        try XCTSkipUnless(
            environment["KERNARIUM_AUTOMATION_HOST"] == "1",
            "the automation host runs only when KERNARIUM_AUTOMATION_HOST=1"
        )
        let lifetime =
            TimeInterval(
                environment["KERNARIUM_AUTOMATION_HOST_SECONDS"] ?? ""
            ) ?? 8 * 3600
        executionTimeAllowance = lifetime + 600

        let channel = try Channel(
            root: URL(fileURLWithPath: NSHomeDirectory())
                .appendingPathComponent("Documents/automation", isDirectory: true)
        )
        let state = HostState(
            nonce: environment["KERNARIUM_AUTOMATION_NONCE"] ?? "",
            deadline: Date().addingTimeInterval(lifetime)
        )
        let heartbeatQueue = DispatchQueue(label: "automation-host.heartbeat")
        let heartbeat = DispatchSource.makeTimerSource(queue: heartbeatQueue)
        heartbeat.schedule(deadline: .now(), repeating: Self.heartbeatInterval)
        heartbeat.setEventHandler { channel.writeState(state.snapshot()) }
        heartbeat.resume()
        // What XCTest keeps the main thread from answering is answered here.
        let answers = AutomationAnswers()
        let watch = DispatchSource.makeTimerSource(
            queue: DispatchQueue(label: "automation-host.answers"))
        watch.schedule(deadline: .now(), repeating: Self.pollInterval)
        watch.setEventHandler { Self.answerWhileBusy(channel, answers) }
        watch.resume()
        defer {
            watch.cancel()
            heartbeat.cancel()
            state.finish()
            // Queued after any beat in flight, so the last state says finished.
            heartbeatQueue.sync { channel.writeState(state.snapshot()) }
        }

        // Before the first command: no application the host makes afterwards
        // lets XCTest answer an alert or a card on the way to an event.
        let interruptionsRefused = AutomationPolicy.refuseInterruptionHandling(
            by: XCUIApplication.self)
        var executor = Executor(
            issues: issues, answers: answers, interruptionsRefused: interruptionsRefused)
        var lastPrune = Date.distantPast
        while Date() < state.deadline {
            for id in channel.readyCommands() {
                switch channel.takeCommand(id) {
                case .pending, .gone:
                    continue
                case .unreadable:
                    channel.forgetCancel(id)
                    channel.writeResult(id, ["ok": false, "error": "the command is not a JSON object"])
                case let .command(command):
                    let op = command["op"] as? String ?? ""
                    let answerBy = answers.begin(
                        id: id, op: op, within: command["within"] as? Double, now: Date())
                    state.begin(id)
                    let result = executor.run(command, id: id, channel: channel, answerBy: answerBy)
                    state.end()
                    channel.forgetCancel(id)
                    if answers.end() {
                        channel.writeResult(id, result)
                    } else {
                        print("AutomationHost: \(op) \(id) returned after it was answered")
                    }
                    if op == "stop" || answers.stopping {
                        return
                    }
                }
            }
            if Date().timeIntervalSince(lastPrune) > 60 {
                channel.pruneOutbox(olderThan: Self.outboxRetention)
                lastPrune = Date()
            }
            RunLoop.current.run(until: Date().addingTimeInterval(Self.pollInterval))
        }
    }

    /// Answers, from the background, the running command once it is past its
    /// bound, and the commands that wait behind it.
    private nonisolated static func answerWhileBusy(
        _ channel: Channel, _ answers: AutomationAnswers
    ) {
        if let late = answers.overdue(now: Date()) {
            channel.writeResult(late.id, late.result)
            print("AutomationHost: \(late.id) answered past its bound; XCTest has not returned")
        }
        guard answers.busy else { return }
        for id in channel.readyCommands() {
            guard let command = channel.look(id),
                let result = answers.waiting(
                    id: id, op: command["op"] as? String ?? "",
                    within: command["within"] as? Double, now: Date()),
                channel.drop(id)
            else { continue }
            channel.writeResult(id, result)
        }
    }
}

/// Collects XCTest issues while a command runs.
private final class IssueSink: @unchecked Sendable {
    private let lock = NSLock()
    private var active = false
    private var messages: [String] = []

    func begin() {
        lock.withLock {
            active = true
            messages = []
        }
    }

    func end() -> [String] {
        lock.withLock {
            active = false
            return messages
        }
    }

    /// Whether the running command has raised an issue.
    var failed: Bool {
        lock.withLock { !messages.isEmpty }
    }

    /// Returns whether the issue was taken by a running command.
    func capture(_ message: String) -> Bool {
        lock.withLock {
            guard active else { return false }
            messages.append(message)
            return true
        }
    }
}

/// What the heartbeat reports.
private final class HostState: @unchecked Sendable {
    let nonce: String
    let deadline: Date
    private let started = Date()
    private let lock = NSLock()
    private var command: String?
    private var commandStarted: Date?
    private var served = 0
    private var finished = false

    init(nonce: String, deadline: Date) {
        self.nonce = nonce
        self.deadline = deadline
    }

    func begin(_ id: String) {
        lock.withLock {
            command = id
            commandStarted = Date()
        }
    }

    func end() {
        lock.withLock {
            command = nil
            commandStarted = nil
            served += 1
        }
    }

    func finish() {
        lock.withLock { finished = true }
    }

    func snapshot() -> [String: Any] {
        lock.withLock {
            var state: [String: Any] = [
                "nonce": nonce,
                "pid": Int(getpid()),
                "started": started.timeIntervalSince1970,
                "time": Date().timeIntervalSince1970,
                "deadline": deadline.timeIntervalSince1970,
                "served": served,
                "finished": finished,
                "thermal": ProcessInfo.processInfo.thermalState.rawValue,
            ]
            if let command, let commandStarted {
                state["command"] = command
                state["commandStarted"] = commandStarted.timeIntervalSince1970
            }
            return state
        }
    }
}

/// The file queue in the runner's data container.
private final class Channel: @unchecked Sendable {
    let inbox: URL
    let outbox: URL
    private let state: URL
    private let files = FileManager.default
    /// When the host first saw the marker of a command that did not parse.
    private var firstSeen: [String: Date] = [:]
    /// Held while a command is taken out of the inbox: two threads do that.
    private let lock = NSLock()

    init(root: URL) throws {
        inbox = root.appendingPathComponent("inbox", isDirectory: true)
        outbox = root.appendingPathComponent("outbox", isDirectory: true)
        state = root.appendingPathComponent("state.json")
        for directory in [inbox, outbox] {
            try files.createDirectory(at: directory, withIntermediateDirectories: true)
        }
        // Commands left from an earlier host were meant for that host.
        for name in (try? files.contentsOfDirectory(atPath: inbox.path)) ?? [] {
            try? files.removeItem(at: inbox.appendingPathComponent(name))
        }
    }

    /// Command identifiers whose ready marker has arrived, oldest first.
    func readyCommands() -> [String] {
        // Another tool may clear the container, directories included.
        try? files.createDirectory(at: inbox, withIntermediateDirectories: true)
        let names = (try? files.contentsOfDirectory(atPath: inbox.path)) ?? []
        return names.filter { $0.hasSuffix(".ready") }
            .map { String($0.dropLast(".ready".count)) }
            .sorted()
    }

    enum Taken {
        case pending
        case gone
        case unreadable
        case command([String: Any])
    }

    /// Takes a command out of the inbox. A command that does not parse yet
    /// may still be arriving; it is given ten seconds from its marker.
    func takeCommand(_ id: String) -> Taken {
        lock.lock()
        defer { lock.unlock() }
        let command = inbox.appendingPathComponent("\(id).json")
        let marker = inbox.appendingPathComponent("\(id).ready")
        // Answered and dropped since it was listed.
        guard files.fileExists(atPath: marker.path) else { return .gone }
        let parsed = look(id)
        if parsed == nil {
            let seen = firstSeen[id] ?? Date()
            firstSeen[id] = seen
            if Date().timeIntervalSince(seen) < 10 {
                return .pending
            }
        }
        firstSeen[id] = nil
        try? files.removeItem(at: command)
        try? files.removeItem(at: marker)
        return parsed.map { .command($0) } ?? .unreadable
    }

    /// The command as it is in the inbox, left there.
    func look(_ id: String) -> [String: Any]? {
        (try? Data(contentsOf: inbox.appendingPathComponent("\(id).json"))).flatMap {
            (try? JSONSerialization.jsonObject(with: $0)) as? [String: Any]
        }
    }

    /// Takes a command out of the inbox that is answered without being run.
    /// False when it was taken already.
    func drop(_ id: String) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        let marker = inbox.appendingPathComponent("\(id).ready")
        guard files.fileExists(atPath: marker.path) else { return false }
        try? files.removeItem(at: inbox.appendingPathComponent("\(id).json"))
        try? files.removeItem(at: marker)
        return true
    }

    /// Whether the sender gave up on a command: it left `<id>.cancel` in the inbox.
    func cancelled(_ id: String) -> Bool {
        files.fileExists(atPath: inbox.appendingPathComponent("\(id).cancel").path)
    }

    func forgetCancel(_ id: String) {
        try? files.removeItem(at: inbox.appendingPathComponent("\(id).cancel"))
    }

    func attachmentURL(_ id: String, extension ext: String) -> URL {
        outbox.appendingPathComponent("\(id).\(ext)")
    }

    func writeResult(_ id: String, _ result: [String: Any]) {
        write(result, to: outbox.appendingPathComponent("\(id).json"))
    }

    func writeState(_ snapshot: [String: Any]) {
        write(snapshot, to: state)
    }

    func pruneOutbox(olderThan age: TimeInterval) {
        let cutoff = Date().addingTimeInterval(-age)
        let names = (try? files.contentsOfDirectory(atPath: outbox.path)) ?? []
        for name in names {
            let url = outbox.appendingPathComponent(name)
            let modified = (try? files.attributesOfItem(atPath: url.path))?[.modificationDate] as? Date
            if let modified, modified < cutoff {
                try? files.removeItem(at: url)
            }
        }
    }

    private func write(_ object: [String: Any], to url: URL) {
        guard
            let data = try? JSONSerialization.data(
                withJSONObject: object, options: [.sortedKeys]
            )
        else { return }
        try? files.createDirectory(
            at: url.deletingLastPathComponent(), withIntermediateDirectories: true
        )
        try? data.write(to: url, options: .atomic)
    }
}

/// Runs one command against the device's user interface.
@MainActor
private struct Executor {
    let issues: IssueSink
    let answers: AutomationAnswers
    private let interruptionsRefused: Bool
    private var applications: [String: XCUIApplication] = [:]
    /// Events are made through the system (`throughSystem`), which also shows
    /// the system's alerts and sheets.
    private let system = XCUIApplication(bundleIdentifier: "com.apple.springboard")
    /// When the running command is to be answered.
    private var answerBy = Date.distantFuture
    /// How long after a press a change of front is waited for.
    private static let settle: TimeInterval = 0.3

    init(issues: IssueSink, answers: AutomationAnswers, interruptionsRefused: Bool) {
        self.issues = issues
        self.answers = answers
        self.interruptionsRefused = interruptionsRefused
    }

    private struct Failure: Error {
        let message: String
    }

    /// Runs one command. Nothing a command does ends the host: a thrown
    /// error, an XCTest issue, and an Objective-C exception XCTest raises all
    /// become the command's error. An exception left to unwind the serve
    /// loop would end the test, and with it the host.
    mutating func run(
        _ command: [String: Any], id: String, channel: Channel, answerBy: Date
    ) -> [String: Any] {
        self.answerBy = answerBy
        issues.begin()
        var result: [String: Any] = [:]
        let exception = KernariumAutomationCatchException {
            do {
                result = try perform(command, id: id, channel: channel)
                result["ok"] = true
            } catch let failure as Failure {
                result = ["ok": false, "error": failure.message]
            } catch {
                result = ["ok": false, "error": "\(error)"]
            }
        }
        if let exception {
            result = [
                "ok": false,
                "error": "XCTest raised \(exception.name.rawValue): \(exception.reason ?? "no reason")",
            ]
        }
        let raised = issues.end()
        if !raised.isEmpty {
            result["ok"] = false
            result["issues"] = raised
            if result["error"] == nil {
                result["error"] = raised.joined(separator: "; ")
            }
        }
        // Issues a command raises are taken from XCTest's record, so the
        // host's log is the only place a failure stays visible. Every line of
        // the text carries the prefix: the supervisor reads xcodebuild's log
        // for lines of xcodebuild's own, and a sender's words (a name it
        // sent) must not be able to start one.
        if result["ok"] as? Bool != true {
            let lines = "\(result["error"] ?? "")"
                .split(omittingEmptySubsequences: false, whereSeparator: \.isNewline)
            print("AutomationHost: \(command["op"] as? String ?? "?") \(id) failed: \(lines.first ?? "")")
            for line in lines.dropFirst() {
                print("AutomationHost:   \(line)")
            }
        }
        return result
    }

    private func bundle(_ command: [String: Any]) -> String {
        command["bundle"] as? String ?? "com.imxieyi.Kernarium"
    }

    private mutating func application(_ command: [String: Any]) -> XCUIApplication {
        let bundle = bundle(command)
        if let app = applications[bundle] {
            return app
        }
        let app = XCUIApplication(bundleIdentifier: bundle)
        applications[bundle] = app
        return app
    }

    private func timeout(_ command: [String: Any], default value: TimeInterval) -> TimeInterval {
        (command["timeout"] as? Double) ?? value
    }

    private func number(_ command: [String: Any], _ key: String) throws -> Double {
        guard let value = command[key] as? Double else {
            throw Failure(message: "the command has no number \(key)")
        }
        return value
    }

    /// Waits on the run loop, where XCTest learns that an application's state
    /// changed.
    private static func wait(_ seconds: TimeInterval) {
        let end = Date().addingTimeInterval(seconds)
        while Date() < end {
            if !RunLoop.current.run(mode: .default, before: end) {
                Thread.sleep(forTimeInterval: 0.02)
            }
        }
    }

    /// Why nothing sent now would reach `bundle`: nil when it is in front.
    private static func notInFront(_ app: XCUIApplication, bundle: String) -> String? {
        wait(0.05)
        let state = app.state
        guard state == .runningForeground else {
            return "\(bundle) is not in front (state \(state.rawValue))"
        }
        return nil
    }

    /// `notInFront` for the commands that press only into our applications.
    private static func notOursInFront(_ app: XCUIApplication, bundle: String) -> String? {
        let automation = Bundle(for: AutomationHost.self).bundleIdentifier ?? ""
        guard AutomationPolicy.isOurs(bundle, automation: automation) else {
            return "\(bundle) is not one of our applications"
        }
        return notInFront(app, bundle: bundle)
    }

    /// What in the application or of the system would take a press or must not
    /// be typed into. It queries the application, so it is asked only with that
    /// in front.
    private static func obstacle(_ app: XCUIApplication) -> String? {
        let system = XCUIApplication(bundleIdentifier: "com.apple.springboard")
        return AutomationPolicy.obstacle(
            appSecureField: { app.secureTextFields.firstMatch.exists },
            systemAlert: { system.alerts.firstMatch.exists },
            systemSheet: {
                // the system's share sheet is shown in the application's own tree
                system.sheets.firstMatch.exists
                    || app.otherElements["ShareSheet.RemoteContainerView"].firstMatch.exists
            },
            systemSecureField: { system.secureTextFields.firstMatch.exists })
    }

    /// Why the running command is over, whatever is in front.
    private func over() -> String? {
        if answers.stopping {
            return "the host is stopping"
        }
        if Date() >= answerBy {
            return "the command's time is up"
        }
        if issues.failed {
            return "XCTest recorded a failure"
        }
        return nil
    }

    /// `place`, a place in `app`, as the same place of the system's screen when
    /// `app` is in front. Before an event and after it XCTest waits, up to a
    /// minute each time, for the application it was asked of to be idle, and one
    /// that draws or animates all the time never is; the system is. With
    /// another application in front `place` is left as it is, as the system's
    /// screen shows something else there.
    private func throughSystem(
        _ place: XCUICoordinate, of app: XCUIApplication
    ) -> XCUICoordinate {
        guard app.state == .runningForeground else { return place }
        let point = place.screenPoint
        return system.coordinate(withNormalizedOffset: .zero)
            .withOffset(CGVector(dx: point.x, dy: point.y))
    }

    /// The middle of `target`, through the system, when it can be pressed where
    /// it stands. Else nil: XCTest brings an element into view only when the
    /// event is asked of the element, and then waits for the application.
    private func middle(of target: XCUIElement, in app: XCUIApplication) -> XCUICoordinate? {
        let frame = target.frame
        guard app.state == .runningForeground,
            app.frame.contains(CGPoint(x: frame.midX, y: frame.midY)), target.isHittable
        else { return nil }
        return throughSystem(
            target.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.5)), of: app)
    }

    /// The permitted button of the VoiceOver dialog in front of Settings, which
    /// the command names by its label or by a point in it. It throws for
    /// anything else, VoiceOver off and another application in front included.
    private mutating func voiceOverDialogButton(_ command: [String: Any]) throws -> XCUIElement {
        let app = application(command)
        if let reason = over() ?? Self.notInFront(app, bundle: AutomationPolicy.settings) {
            throw Failure(message: "nothing was pressed: \(reason)")
        }
        guard UIAccessibility.isVoiceOverRunning else {
            throw Failure(
                message: "nothing was pressed: VoiceOver is not running, and in Settings a "
                    + "double tap only answers VoiceOver's own dialogs")
        }
        // The system's alert lies over the application's.
        let shown = [system.alerts, system.sheets, app.alerts, app.sheets]
        guard let query = shown.first(where: { $0.firstMatch.exists }), query.count == 1 else {
            throw Failure(message: "nothing was pressed: not exactly one dialog is in front")
        }
        let dialog = query.firstMatch
        guard
            let permitted = AutomationPolicy.voiceOverButton(
                title: dialog.label,
                buttons: dialog.buttons.allElementsBoundByIndex.map(\.label))
        else {
            throw Failure(
                message: "nothing was pressed: the dialog in front is not one of VoiceOver's own")
        }
        let button = dialog.buttons[permitted]
        let named: Bool
        if let x = command["x"] as? Double, let y = command["y"] as? Double {
            named = button.frame.contains(CGPoint(x: app.frame.minX + x, y: app.frame.minY + y))
        } else {
            named = command["label"] as? String == permitted
        }
        guard named else {
            throw Failure(
                message: "nothing was pressed: only the button \(permitted) of this dialog is "
                    + "activated, named by --label or by a point in it")
        }
        return button
    }

    /// A double tap naming Settings, for the one thing it is allowed there. A
    /// screen reader activates what it has focused, wherever it is touched, so
    /// the button is touched once first, which focuses it.
    private mutating func answerVoiceOver(_ command: [String: Any]) throws -> [String: Any] {
        let button = try voiceOverDialogButton(command)
        let label = button.label
        button.tap()
        Self.wait(1)
        // Gone already: that touch was taken as a tap on the permitted button.
        if !button.exists {
            return ["label": label]
        }
        try voiceOverDialogButton(command).doubleTap()
        return ["label": label]
    }

    /// Why a double tap is not made now: nil when nothing says so.
    private func requireInFront(_ app: XCUIApplication, bundle: String) throws {
        let reason = AutomationPolicy.beforePress(
            over: { self.over() },
            front: { Self.notOursInFront(app, bundle: bundle) },
            obstacle: { Self.obstacle(app) })
        if let reason {
            throw Failure(message: "nothing was pressed: \(reason)")
        }
    }

    /// A point given as an offset in points from the application's frame
    /// origin; springboard's frame is the whole screen.
    private func point(_ app: XCUIApplication, x: Double, y: Double) -> XCUICoordinate {
        app.coordinate(withNormalizedOffset: .zero).withOffset(CGVector(dx: x, dy: y))
    }

    private static func orientation(named name: String) -> UIDeviceOrientation? {
        switch name {
        case "portrait": .portrait
        case "portraitUpsideDown": .portraitUpsideDown
        case "landscapeLeft": .landscapeLeft
        case "landscapeRight": .landscapeRight
        default: nil
        }
    }

    private static func name(of orientation: UIDeviceOrientation) -> String {
        switch orientation {
        case .portrait: "portrait"
        case .portraitUpsideDown: "portraitUpsideDown"
        case .landscapeLeft: "landscapeLeft"
        case .landscapeRight: "landscapeRight"
        case .faceUp: "faceUp"
        case .faceDown: "faceDown"
        default: "unknown"
        }
    }

    /// The element a command names by accessibility identifier or label.
    private func element(_ command: [String: Any], in app: XCUIApplication) throws -> XCUIElement {
        let query = app.descendants(matching: .any)
        if let identifier = command["id"] as? String {
            return query.matching(identifier: identifier).firstMatch
        }
        if let label = command["label"] as? String {
            return query.matching(NSPredicate(format: "label == %@", label)).firstMatch
        }
        throw Failure(message: "the command names no element (id or label)")
    }

    /// One hardware-keyboard press as `entry` names it: a `key` and its `modifiers`.
    private func keyPress(
        _ entry: [String: Any]
    ) throws -> (key: String, flags: XCUIElement.KeyModifierFlags) {
        guard let key = entry["key"] as? String else {
            throw Failure(message: "the command names no key")
        }
        // typeKey raises for anything but one UTF-16 code unit.
        guard key.utf16.count == 1 else {
            throw Failure(
                message:
                    "a key is one UTF-16 character, not \(key.debugDescription); type text with the type command")
        }
        var flags: XCUIElement.KeyModifierFlags = []
        for name in entry["modifiers"] as? [String] ?? [] {
            switch name {
            case "shift": flags.insert(.shift)
            case "control": flags.insert(.control)
            case "option": flags.insert(.option)
            case "command": flags.insert(.command)
            default: throw Failure(message: "unknown modifier \(name.debugDescription)")
            }
        }
        return (key, flags)
    }

    private mutating func perform(
        _ command: [String: Any],
        id: String,
        channel: Channel
    ) throws -> [String: Any] {
        let op = command["op"] as? String ?? ""
        if let refusal = AutomationPolicy.eventRefusal(
            operation: op, interruptionsRefused: interruptionsRefused)
        {
            throw Failure(message: refusal)
        }
        switch op {
        case "ping", "stop":
            return [:]

        case "launch":
            let app = application(command)
            app.launchArguments = command["arguments"] as? [String] ?? []
            app.launchEnvironment = command["environment"] as? [String: String] ?? [:]
            app.launch()
            return ["state": app.state.rawValue]

        case "activate":
            let app = application(command)
            app.activate()
            return ["state": app.state.rawValue]

        case "terminate":
            let app = application(command)
            app.terminate()
            return ["state": app.state.rawValue]

        case "state":
            return ["state": application(command).state.rawValue]

        case "tap":
            let app = application(command)
            if let x = command["x"] as? Double, let y = command["y"] as? Double {
                throughSystem(point(app, x: x, y: y), of: app).tap()
                Self.wait(Self.settle)
                return [:]
            }
            let target = try element(command, in: app)
            guard target.waitForExistence(timeout: timeout(command, default: 5)) else {
                throw Failure(message: "no such element")
            }
            // Read before the tap, which can take the element away.
            let label = target.label
            if let place = middle(of: target, in: app) {
                place.tap()
                Self.wait(Self.settle)
            } else {
                target.tap()
            }
            return ["label": label]

        case "double-tap":
            if bundle(command) == AutomationPolicy.settings {
                return try answerVoiceOver(command)
            }
            // Two touches at one point in one XCTest gesture, so that no time
            // between two commands lies between them: a screen reader that
            // waits for a double tap takes them as one.
            let app = application(command)
            let limit = timeout(command, default: 5)
            guard (0...AutomationPolicy.maximumDoubleTapWait).contains(limit) else {
                throw Failure(
                    message: "a double tap waits 0 to \(Int(AutomationPolicy.maximumDoubleTapWait)) seconds")
            }
            if let x = command["x"] as? Double, let y = command["y"] as? Double {
                try requireInFront(app, bundle: bundle(command))
                // A point beside the application would tap whatever is there.
                let size = app.frame.size
                guard x >= 0, y >= 0, x < size.width, y < size.height else {
                    throw Failure(message: "the point is outside the application")
                }
                try requireInFront(app, bundle: bundle(command))
                throughSystem(point(app, x: x, y: y), of: app).doubleTap()
                Self.wait(Self.settle)
                return [:]
            }
            let target = try element(command, in: app)
            // Before the wait and after it, which can be long.
            try requireInFront(app, bundle: bundle(command))
            // Not waitForExistence: XCTest goes on for minutes asking an
            // application that has left the front.
            let until = Date().addingTimeInterval(limit)
            while true {
                if let reason = Self.notInFront(app, bundle: bundle(command)) {
                    throw Failure(message: "nothing was pressed: \(reason)")
                }
                if target.exists {
                    break
                }
                if Date() >= until || self.over() != nil {
                    throw Failure(message: "no such element")
                }
                Self.wait(0.25)
            }
            let label = target.label
            let place = middle(of: target, in: app)
            try requireInFront(app, bundle: bundle(command))
            if let place {
                place.doubleTap()
            } else {
                target.doubleTap()
            }
            Self.wait(Self.settle)
            return ["label": label]

        case "drag":
            // Presses, drags at the given speed, then holds before lifting;
            // a held start is what picks up a window's resize handle.
            let app = application(command)
            let start = throughSystem(
                point(app, x: try number(command, "x1"), y: try number(command, "y1")), of: app)
            let end = throughSystem(
                point(app, x: try number(command, "x2"), y: try number(command, "y2")), of: app)
            let velocity =
                (command["velocity"] as? Double)
                .map { XCUIGestureVelocity(rawValue: CGFloat($0)) } ?? .default
            start.press(
                forDuration: command["press"] as? Double ?? 0.5,
                thenDragTo: end,
                withVelocity: velocity,
                thenHoldForDuration: command["hold"] as? Double ?? 0
            )
            Self.wait(Self.settle)
            return [:]

        case "orientation":
            // Without a name the command only reports the orientation.
            if let name = command["orientation"] as? String {
                guard let orientation = Self.orientation(named: name) else {
                    throw Failure(message: "unknown orientation \(name)")
                }
                XCUIDevice.shared.orientation = orientation
            }
            return ["orientation": Self.name(of: XCUIDevice.shared.orientation)]

        case "siri":
            // A typed request starts a real Siri session, which interrupts
            // the audio session of the application under test.
            guard let text = command["text"] as? String, !text.isEmpty else {
                throw Failure(message: "the command names no Siri request")
            }
            XCUIDevice.shared.siriService.activate(voiceRecognitionText: text)
            return [:]

        case "wait":
            let app = application(command)
            let target = try element(command, in: app)
            let limit = timeout(command, default: 10)
            let present =
                command["gone"] as? Bool == true
                ? target.waitForNonExistence(timeout: limit)
                : target.waitForExistence(timeout: limit)
            guard present else {
                throw Failure(
                    message: "the element did not \(command["gone"] as? Bool == true ? "disappear" : "appear")")
            }
            return [:]

        case "exists":
            let app = application(command)
            let target = try element(command, in: app)
            return ["exists": target.exists]

        case "type":
            let text = command["text"] as? String ?? ""
            let app = application(command)
            if let reason = Self.notInFront(app, bundle: bundle(command)) {
                throw Failure(message: "nothing was typed: \(reason)")
            }
            app.typeText(text)
            return [:]

        case "key":
            let press = try keyPress(command)
            // The script resolves key names to characters XCTest delivers.
            if let reason = Self.notInFront(application(command), bundle: bundle(command)) {
                throw Failure(message: "nothing was pressed: \(reason)")
            }
            system.typeKey(press.key, modifierFlags: press.flags)
            Self.wait(Self.settle)
            return [:]

        case "keys":
            // Several presses in one command: an application that takes a
            // hardware keyboard away some seconds after its last key keeps it
            // over all of them, which separate commands cannot promise.
            guard let entries = command["keys"] as? [[String: Any]], !entries.isEmpty else {
                throw Failure(message: "the command names no keys")
            }
            // Every entry is read before the first key is pressed.
            let presses = try entries.map(keyPress)
            let gap = command["gap"] as? Double ?? 0
            let lead = command["lead"] as? Double ?? 0
            if let refusal = AutomationPolicy.refusal(count: presses.count, gap: gap, lead: lead) {
                throw Failure(message: refusal)
            }
            if entries.contains(where: {
                AutomationPolicy.leavesTheApplication(
                    key: $0["key"] as? String ?? "", modifiers: $0["modifiers"] as? [String] ?? [])
            }) {
                throw Failure(message: "a shortcut of the system is not pressed")
            }
            let app = application(command)
            let name = bundle(command)
            let pressingEnds = Date().addingTimeInterval(
                AutomationPolicy.pressingTime(within: command["within"] as? Double))
            // Asked before each press: the first failure ends the command.
            func stop() -> String? {
                AutomationPolicy.beforePress(
                    over: {
                        if channel.cancelled(id) {
                            return "the sender gave up"
                        }
                        return Date() >= pressingEnds ? "the command's time is up" : self.over()
                    },
                    front: { Self.notOursInFront(app, bundle: name) },
                    obstacle: { Self.obstacle(app) })
            }
            answers.pressed(0, of: presses.count)
            if lead > 0 {
                // Shift alone, so that an application that takes a keyboard
                // only when a key goes down has it before the first of the
                // keys named. XCTest has no press of a modifier by itself,
                // and perform(withKeyModifiers:) keeps it for seconds; F19
                // does not reach an application, so only the Shift does.
                if let reason = stop() {
                    throw Failure(message: "no key was pressed: \(reason)")
                }
                system.typeKey(XCUIKeyboardKey.F19, modifierFlags: .shift)
                Self.wait(lead)
            }
            let system = self.system
            let done = AutomationPolicy.press(
                presses,
                gap: gap,
                pause: { Self.wait($0) },
                stop: stop,
                send: { system.typeKey($0.key, modifierFlags: $0.flags) },
                left: {
                    Self.wait(Self.settle)
                    return Self.notInFront(app, bundle: name)
                },
                counted: { answers.pressed($0, of: presses.count) }
            )
            if let reason = done.stopped {
                throw Failure(message: "stopped after \(done.count) of \(presses.count) keys: \(reason)")
            }
            return ["pressed": done.count, "longestGap": (done.longestGap * 1000).rounded() / 1000]

        case "tree":
            return ["tree": application(command).debugDescription]

        case "screenshot":
            let png = XCUIScreen.main.screenshot().pngRepresentation
            let url = channel.attachmentURL(id, extension: "png")
            try FileManager.default.createDirectory(
                at: url.deletingLastPathComponent(), withIntermediateDirectories: true
            )
            try png.write(to: url, options: .atomic)
            return ["file": url.lastPathComponent]

        default:
            throw Failure(message: "unknown op \(op)")
        }
    }
}
