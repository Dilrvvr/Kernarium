// SPDX-License-Identifier: GPL-2.0-or-later

#if DEBUG
import AndariumCore
import CoreGraphics
import Foundation
import GuestHostCore
import Metal
import Testing
import UIKit
@testable import Andarium

/// Opt-in (`ANDARIUM_STYLUS_TESTS=1`, in the test runner's environment as
/// `TEST_RUNNER_ANDARIUM_STYLUS_TESTS`, selecting only this suite): a real
/// Android behind the production scene root, with the guest's stylus driven
/// the way the display view drives it (the view's own owner of the stylus
/// state) and read back from the guest's event nodes through adb. No Apple
/// Pencil is involved: the tests show the host's handling of what UIKit would
/// say, not what UIKit says. Debug builds only (the scripted owner is Debug's).
///
/// They need the staged system image and the Android runtime packaged for the
/// Simulator ([`Andarium/README.md`](../README.md#build)). On an iPad the
/// guest has the stylus and every check runs; on an iPhone the guest has none
/// and the only check is that it is absent and the touchscreen is as before.
@MainActor
struct StylusGuestTests {
    private static var enabled: Bool {
        ProcessInfo.processInfo.environment["ANDARIUM_STYLUS_TESTS"] == "1"
    }

    private static let stylusName = "Kernarium Stylus"
    private static let touchscreenName = "Kernarium Touchscreen"

    // MARK: Records

    fileprivate struct Record: Equatable {
        let type: UInt16
        let code: UInt16
        let value: Int32

        static let synchronize: UInt16 = 0
        static let key: UInt16 = 1
        static let absolute: UInt16 = 3
        static let toolPen: UInt16 = 0x140
        static let toolRubber: UInt16 = 0x141
        static let touch: UInt16 = 0x14a
        static let button: UInt16 = 0x14b
        static let pressure: UInt16 = 0x18
        static let distance: UInt16 = 0x19
        static let trackingId: UInt16 = 0x39

        /// 64-bit struct timeval, then type, code and value.
        static func decode(_ data: Data) -> [Record] {
            let size = 24
            return stride(from: 0, to: data.count - size + 1, by: size).map { offset in
                let record = data.subdata(in: offset..<offset + size)
                return Record(
                    type: record.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 16, as: UInt16.self) },
                    code: record.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 18, as: UInt16.self) },
                    value: record.withUnsafeBytes { $0.loadUnaligned(fromByteOffset: 20, as: Int32.self) })
            }
        }
    }

    /// The stylus node's stream, report by report, as tool, tip and button.
    fileprivate struct Trace {
        struct Pen: Equatable, CustomStringConvertible {
            var pen = false
            var rubber = false
            var tip = false
            var button = false
            var pressure: Int32 = 0
            var distance: Int32 = 0
            var isNeutral: Bool { self == Pen() }
            var description: String {
                "pen \(pen) rubber \(rubber) tip \(tip) button \(button) pressure \(pressure) distance \(distance)"
            }
            var label: String {
                guard pen || rubber else { return "-" }
                return (rubber ? "E" : "P") + (tip ? "t" : "") + (button ? "b" : "")
            }
        }

        var final = Pen()
        var reports = 0
        /// The states in order, a repeat left out: "- P Pt P -".
        var labels: [String] = []
        var sawProximity = false
        var sawContact = false
        var sawEraser = false
        var sawButton = false
        /// How many times the pen came into range.
        var entries = 0

        var text: String { labels.joined(separator: " ") }

        init(_ records: [Record]) {
            var pen = Pen()
            for record in records {
                if record.type == Record.synchronize, record.code == 0 {
                    reports += 1
                    let label = pen.label
                    if labels.last != label {
                        if label != "-", labels.last == nil || labels.last == "-" { entries += 1 }
                        labels.append(label)
                    }
                    sawProximity = sawProximity || pen.pen || pen.rubber
                    sawContact = sawContact || pen.tip
                    sawEraser = sawEraser || pen.rubber
                    sawButton = sawButton || pen.button
                } else if record.type == Record.key {
                    switch record.code {
                    case Record.toolPen: pen.pen = record.value != 0
                    case Record.toolRubber: pen.rubber = record.value != 0
                    case Record.touch: pen.tip = record.value != 0
                    case Record.button: pen.button = record.value != 0
                    default: break
                    }
                } else if record.type == Record.absolute {
                    switch record.code {
                    case Record.pressure: pen.pressure = record.value
                    case Record.distance: pen.distance = record.value
                    default: break
                    }
                }
            }
            final = pen
        }
    }

    /// The touchscreen node's contacts: the BTN_TOUCH values and the tracking
    /// IDs, in order.
    fileprivate struct Fingers {
        var tips: [Int32] = []
        var ids: [Int32] = []
        init(_ records: [Record]) {
            for record in records {
                if record.type == Record.key, record.code == Record.touch { tips.append(record.value) }
                if record.type == Record.absolute, record.code == Record.trackingId { ids.append(record.value) }
            }
        }
    }

    // MARK: Reading the guest's nodes

    /// A raw reader of the stylus's and the touchscreen's nodes, which keeps
    /// running for a whole test and hands over what came since the last look.
    fileprivate final class Readers {
        let operations: AdbGuestOperations
        private let stylusFile = "/data/local/tmp/andarium-stylus-pen.evdev"
        private let touchFile = "/data/local/tmp/andarium-stylus-touch.evdev"
        private var offsets = (stylus: 0, touch: 0)
        private var processes: [Int] = []
        private(set) var stylus: [Record] = []
        private(set) var touch: [Record] = []

        init(_ operations: AdbGuestOperations) {
            self.operations = operations
        }

        private func start(_ node: String, into file: String) async throws -> Int {
            let started = try await operations.shell(
                "rm -f \(file); nohup timeout 1800 cat \(node) > \(file) 2>/dev/null </dev/null & echo $!",
                limit: .seconds(15)).text.trimmingCharacters(in: .whitespacesAndNewlines)
            return try #require(Int(started), "no reader process: \(started)")
        }

        func begin(stylusNode: String, touchNode: String) async throws {
            offsets = (0, 0)
            stylus = []
            touch = []
            processes = [try await start(stylusNode, into: stylusFile), try await start(touchNode, into: touchFile)]
            try await Task.sleep(for: .seconds(1))
            _ = try await collect()
            take()
        }

        /// Reads what the nodes delivered since the last read and keeps it.
        @discardableResult
        func collect() async throws -> (stylus: Int, touch: Int) {
            func fetch(_ file: String, from offset: Int) async throws -> [Record] {
                let data = try await operations.shell("tail -c +\(offset + 1) \(file)", limit: .seconds(15)).stdout
                return Record.decode(data.prefix(data.count - data.count % 24))
            }
            let pen = try await fetch(stylusFile, from: offsets.stylus)
            let fingers = try await fetch(touchFile, from: offsets.touch)
            offsets.stylus += pen.count * 24
            offsets.touch += fingers.count * 24
            stylus += pen
            touch += fingers
            return (pen.count, fingers.count)
        }

        /// What has been read, and starts again from nothing.
        @discardableResult
        func take() -> (stylus: [Record], touch: [Record]) {
            defer {
                stylus = []
                touch = []
            }
            return (stylus, touch)
        }

        func end() async {
            let list = processes.map(String.init).joined(separator: " ")
            _ = try? await operations.shell("kill \(list); rm -f \(stylusFile) \(touchFile)", limit: .seconds(15))
            processes = []
        }
    }

    private func node(named name: String, _ operations: AdbGuestOperations) async throws -> String {
        let text = try await operations.shell("getevent -p -l", limit: .seconds(15)).text
        let device = try #require(
            text.components(separatedBy: "add device ").dropFirst().first { $0.contains("\"\(name)\"") },
            "getevent lists no \(name): \(text)")
        let line = try #require(device.split(separator: "\n").first)
        let path = try #require(line.split(separator: ":").last).trimmingCharacters(in: .whitespaces)
        try #require(path.hasPrefix("/dev/input/event"), "\(line)")
        return path
    }

    /// The part of `dumpsys input` that describes the device named `name`, or
    /// nil when Android lists none.
    private func block(named name: String, in dump: String) -> String? {
        func startsDevice(_ line: String) -> Bool {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            guard trimmed.hasPrefix("Device ") else { return false }
            return trimmed.dropFirst("Device ".count).first.map { $0.isNumber || $0 == "-" } ?? false
        }
        let lines = dump.components(separatedBy: "\n")
        guard let start = lines.firstIndex(where: { startsDevice($0) && $0.hasSuffix(": \(name)") }) else {
            return nil
        }
        let rest = lines[(start + 1)...]
        let end = rest.firstIndex(where: startsDevice) ?? lines.endIndex
        return lines[start..<end].joined(separator: "\n")
    }

    // MARK: The display and the runtime

    private func displayViews() -> [GuestMetalView] {
        var found: [GuestMetalView] = []
        func walk(_ view: UIView) {
            if let metal = view as? GuestMetalView { found.append(metal) }
            for child in view.subviews { walk(child) }
        }
        for scene in UIApplication.shared.connectedScenes {
            for window in (scene as? UIWindowScene)?.windows ?? [] { walk(window) }
        }
        return found
    }

    private func firstWindow() -> UIWindow? {
        for scene in UIApplication.shared.connectedScenes {
            if let window = (scene as? UIWindowScene)?.windows.first { return window }
        }
        return nil
    }

    private static func leave() {
        let center = NotificationCenter.default
        center.post(name: UIApplication.willResignActiveNotification, object: UIApplication.shared)
        center.post(name: UIApplication.didEnterBackgroundNotification, object: UIApplication.shared)
    }

    private static func returnToForeground() {
        let center = NotificationCenter.default
        center.post(name: UIApplication.willEnterForegroundNotification, object: UIApplication.shared)
        center.post(name: UIApplication.didBecomeActiveNotification, object: UIApplication.shared)
    }

    /// A pose in the touchscreen's range: 0 through 32767 on both axes.
    private static func pose(
        _ x: Double, _ y: Double = 16000, distance: Double = 0, force: Double = 0, inside: Bool = true
    ) -> GuestStylusPose {
        GuestStylusPose(
            x: x, y: y, inside: inside, force: force * 4, maximumForce: force > 0 ? 4 : 0, altitude: .pi / 3,
            azimuthX: 1, azimuthY: 0, distance: distance)
    }

    private static func finger(down: Bool) {
        kernarium_runtime_loader_send_touch(0, 8000, 24000, down ? 1 : 0)
    }

    private func eventually(seconds: Int = 30, _ condition: () async throws -> Bool) async rethrows -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while ContinuousClock.now < deadline {
            if try await condition() { return true }
            try? await Task.sleep(for: .milliseconds(250))
        }
        return try await condition()
    }

    // MARK: D1, D2 and D3: the device, the fingers, the mouse's hover

    @Test(.timeLimit(.minutes(30)))
    func theStylusIsADeviceOfAnIPadAndTheFingersAndTheMouseStayAsTheyWere() async throws {
        guard Self.enabled else { return }
        try await withAndroidGuest { model, operations in
            let idiom = UIDevice.current.userInterfaceIdiom
            let expectsStylus = model.host.hasStylusDevice
            #expect(expectsStylus == (idiom == .pad), "idiom \(idiom.rawValue)")
            let listing = try await operations.shell("getevent -p -l", limit: .seconds(15)).text
            let dump = try await operations.shell("dumpsys input", limit: .seconds(30)).text
            print("STYLUS_D1|idiom \(idiom.rawValue)|expects \(expectsStylus)|devices:\n\(listing)")

            // D1: the stylus is a device of an iPad's guest and of no other.
            let listed = listing.contains("\"\(Self.stylusName)\"")
            #expect(listed == expectsStylus, "getevent lists the stylus \(listed), the host has one: \(expectsStylus)")
            #expect(dump.contains(": \(Self.stylusName)") == expectsStylus)

            // D2: the touchscreen is the finger's, as before.
            let touchNode = try await node(named: Self.touchscreenName, operations)
            let readers = Readers(operations)
            let stylusNode = expectsStylus ? try await node(named: Self.stylusName, operations) : touchNode
            try await readers.begin(stylusNode: stylusNode, touchNode: touchNode)
            defer { Task { await readers.end() } }

            // A tap, a pan and a pinch.
            Self.finger(down: true)
            try await Task.sleep(for: .milliseconds(80))
            Self.finger(down: false)
            try await Task.sleep(for: .milliseconds(300))
            kernarium_runtime_loader_send_touch(0, 6000, 12000, 1)
            for step in 1...5 {
                try await Task.sleep(for: .milliseconds(30))
                kernarium_runtime_loader_send_touch(0, 6000, UInt32(12000 + step * 1500), 1)
            }
            kernarium_runtime_loader_send_touch(0, 6000, 19500, 0)
            try await Task.sleep(for: .milliseconds(300))
            kernarium_runtime_loader_send_touch(0, 12000, 16000, 1)
            kernarium_runtime_loader_send_touch(1, 20000, 16000, 1)
            for step in 1...4 {
                try await Task.sleep(for: .milliseconds(30))
                kernarium_runtime_loader_send_touch(0, UInt32(12000 - step * 1500), 16000, 1)
                kernarium_runtime_loader_send_touch(1, UInt32(20000 + step * 1500), 16000, 1)
            }
            kernarium_runtime_loader_send_touch(0, 6000, 16000, 0)
            kernarium_runtime_loader_send_touch(1, 26000, 16000, 0)
            try await Task.sleep(for: .milliseconds(500))
            try await readers.collect()
            let seen = readers.take()
            let fingers = Fingers(seen.touch)
            print("STYLUS_D2|touch node: BTN_TOUCH \(fingers.tips) tracking ids \(fingers.ids)|stylus node records \(expectsStylus ? String(seen.stylus.count) : "none: no stylus device")")
            // One tap, one pan and one pinch: four contacts' worth of BTN_TOUCH
            // edges and tracking ids, and nothing on the stylus's node.
            #expect(fingers.tips == [1, 0, 1, 0, 1, 0], "BTN_TOUCH \(fingers.tips)")
            #expect(fingers.ids.filter { $0 >= 0 }.count == 4, "tracking ids \(fingers.ids)")
            if expectsStylus { #expect(seen.stylus.isEmpty, "the stylus node moved for fingers: \(seen.stylus.count)") }

            // The soft keyboard is decided by the hardware keyboard: the
            // stylus is not an alphabetic one (Android types its keys as
            // non-alphabetic, as it does the side keys and a gamepad).
            let keyboards = try await operations.shell(
                "dumpsys input | grep -E 'KeyboardType|Device [0-9-]+:'", limit: .seconds(30)).text
            print("STYLUS_D2|keyboard types:\n\(keyboards)")
            if let pen = block(named: Self.stylusName, in: dump) {
                #expect(!pen.contains("KeyboardType: 2"), "the stylus is alphabetic: \(pen)")
            }
            #expect(block(named: "Kernarium Hardware Keyboard", in: dump) == nil)

            guard expectsStylus else { return }

            // The stylus as Android lists it.
            let device = try #require(
                listing.components(separatedBy: "add device ").dropFirst()
                    .first { $0.contains("\"\(Self.stylusName)\"") })
            for needle in [
                "BTN_DIGI", "BTN_TOOL_RUBBER", "BTN_TOUCH", "BTN_STYLUS", "ABS_X", "ABS_Y", "ABS_PRESSURE",
                "ABS_TILT_X", "ABS_TILT_Y", "ABS_DISTANCE", "INPUT_PROP_DIRECT",
            ] {
                #expect(device.contains(needle), "the stylus lacks \(needle): \(device)")
            }
            let neutral = device.components(separatedBy: "\n")
                .filter { $0.contains("ABS_PRESSURE") || $0.contains("ABS_DISTANCE") }
            #expect(neutral.allSatisfy { $0.contains("value 0,") }, "not neutral at boot: \(neutral)")

            // D3: the pointer's hover recogniser never takes a Pencil, and the
            // Pencil's takes only a Pencil.
            let views = displayViews()
            let view = try #require(views.first, "no display view in the windows")
            let hovers = (view.gestureRecognizers ?? []).compactMap { $0 as? UIHoverGestureRecognizer }
            let pencil = UITouch.TouchType.pencil.rawValue
            let sets = hovers.map { Set($0.allowedTouchTypes.map(\.intValue)) }
            print("STYLUS_D3|hover recognisers' touch types: \(sets)")
            // The view's own two (and UIKit's, which the Pencil interaction and
            // the pointer interaction add): the pointer's takes the system
            // pointer alone, and no recogniser that takes a Pencil takes
            // anything else.
            #expect(sets.contains([UITouch.TouchType.indirectPointer.rawValue]), "the mouse's recogniser: \(sets)")
            #expect(sets.contains([pencil]), "the Pencil's recogniser: \(sets)")
            #expect(sets.filter { $0.contains(pencil) }.allSatisfy { $0 == [pencil] }, "a recogniser takes a Pencil and more: \(sets)")
        }
    }

    // MARK: D4: the event list

    private enum Variant: String, CaseIterable {
        case hover, touch
    }

    @MainActor
    private final class Rig {
        let operations: AdbGuestOperations
        let readers: Readers
        let runtime: LiveRuntime
        let state: GuestStylusState
        var view: GuestMetalView
        var run: GuestStylusScriptRun

        init(
            operations: AdbGuestOperations, readers: Readers, runtime: LiveRuntime, state: GuestStylusState,
            view: GuestMetalView, run: GuestStylusScriptRun
        ) {
            self.operations = operations
            self.readers = readers
            self.runtime = runtime
            self.state = state
            self.view = view
            self.run = run
        }

        /// The view takes the state over again (a forced release, then a new
        /// token), which a replacement of the view does.
        func retake() throws {
            view.stylus = nil
            view.stylus = state
            run = try #require(view.scriptedStylusRun(), "the view has no scripted owner")
        }

        func requireHeld(_ variant: Variant) throws {
            try #require(state.phase == (variant == .hover ? .hover : .contact))
        }

        /// Keep supplying UIKit's hover changes during asynchronous guest
        /// setup. If it has already ended, the precondition must fail.
        func whileHeld<T>(
            _ variant: Variant, run: GuestStylusScriptRun, at x: Double,
            _ body: @MainActor () async throws -> T
        ) async throws -> T {
            let samples = Task {
                guard variant == .hover else { return }
                while !Task.isCancelled {
                    do { try await Task.sleep(for: .milliseconds(50)) } catch { return }
                    guard !Task.isCancelled, state.phase == .hover else { return }
                    run.perform(.hover(StylusGuestTests.pose(x, distance: 0.3)))
                }
            }
            defer { samples.cancel() }
            return try await body()
        }
    }

    private func hold(_ variant: Variant, _ rig: Rig) async throws {
        rig.run.perform(.hover(Self.pose(12000, distance: 0.3)))
        try await Task.sleep(for: .milliseconds(30))
        if variant == .touch {
            rig.run.perform(.down(Self.pose(12000, force: 0.5)))
            try await Task.sleep(for: .milliseconds(30))
            rig.run.perform(.move(Self.pose(13000, force: 0.5)))
            try await Task.sleep(for: .milliseconds(30))
            rig.run.perform(.move(Self.pose(14000, force: 0.5)))
        } else {
            rig.run.perform(.hover(Self.pose(13000, distance: 0.3)))
        }
    }

    /// Ends what `hold` began, the way UIKit does.
    private func finish(_ variant: Variant, _ rig: Rig) async throws {
        if variant == .touch { rig.run.perform(.up(nil)) }
        try await Task.sleep(for: .milliseconds(30))
        rig.run.perform(.hoverEnd)
        try await Task.sleep(for: .milliseconds(100))
    }

    /// One event with the Pencil `variant`: hold it, act, wait, tap a finger
    /// 100 ms later, and look at what both nodes delivered; then see that the
    /// Pencil works again. Returns the stylus trace for the event's own checks.
    @discardableResult
    private func play(
        _ event: String, _ variant: Variant, _ rig: Rig, checking extra: ((Trace) -> String?)? = nil,
        _ body: (Variant) async throws -> Void
    ) async throws -> Trace {
        let name = "\(event) \(variant.rawValue)"
        _ = try await rig.readers.collect()
        let stray = rig.readers.take()
        #expect(stray.stylus.isEmpty && stray.touch.isEmpty, "\(name): the nodes moved before the event: \(stray)")
        #expect(
            await eventually { rig.state.isActive },
            "\(name): the stylus never became active (\(String(describing: rig.state.phase)))")
        try await hold(variant, rig)
        try rig.requireHeld(variant)
        try await body(variant)
        try await Task.sleep(for: .milliseconds(400))
        // A finger 100 ms after.
        try await Task.sleep(for: .milliseconds(100))
        Self.finger(down: true)
        try await Task.sleep(for: .milliseconds(80))
        Self.finger(down: false)
        try await Task.sleep(for: .milliseconds(500))
        try await rig.readers.collect()
        let seen = rig.readers.take()
        let trace = Trace(seen.stylus)
        let fingers = Fingers(seen.touch)
        print("STYLUS_D4|\(name)|reports \(trace.reports)|\(trace.text)|final \(trace.final)|finger BTN_TOUCH \(fingers.tips) ids \(fingers.ids)")
        #expect(trace.final.isNeutral, "\(name): the guest's stylus is not neutral: \(trace.final) after \(trace.text)")
        #expect(variant == .hover ? trace.sawProximity : trace.sawContact, "\(name): the held state never reached the guest: \(trace.text)")
        #expect(fingers.tips == [1, 0], "\(name): the finger's tap: BTN_TOUCH \(fingers.tips)")
        #expect(rig.state.phase == .out, "\(name): the state is \(rig.state.phase)")
        if let failure = extra?(trace) { Issue.record("\(name): \(failure)") }

        // The Pencil is usable again: a hover comes in and goes out.
        rig.run.perform(.hover(Self.pose(9000, distance: 0.2)))
        try await Task.sleep(for: .milliseconds(150))
        rig.run.perform(.hoverEnd)
        try await Task.sleep(for: .milliseconds(400))
        try await rig.readers.collect()
        let again = Trace(rig.readers.take().stylus)
        #expect(again.labels == ["P", "-"], "\(name): the Pencil after the event: \(again.text)")
        #expect(again.final.isNeutral)
        return trace
    }

    private func guestAnswers(_ operations: AdbGuestOperations, seconds: Int = 120) async -> Bool {
        await eventually(seconds: seconds) {
            (try? await operations.shell("echo ok", limit: .seconds(10)))?.text == "ok\n"
        }
    }

    @Test(.timeLimit(.minutes(60)))
    func everyEventThatEndsTheHostsHoldOnTheGuestsStylusLeavesItNeutralAndFreeToUse() async throws {
        guard Self.enabled else { return }
        try await withAndroidGuest { model, operations in
            try #require(model.host.hasStylusDevice, "not an iPad: the guest has no stylus")
            let runtime = try #require(model.driver as? LiveRuntime)
            let state = try #require(runtime.stylus)
            let view = try #require(displayViews().first, "no display view in the windows")
            let run = try #require(view.scriptedStylusRun(), "the display view has no stylus")
            let readers = Readers(operations)
            let stylusNode = try await node(named: Self.stylusName, operations)
            let touchNode = try await node(named: Self.touchscreenName, operations)
            try await readers.begin(stylusNode: stylusNode, touchNode: touchNode)
            defer { Task { await readers.end() } }
            defer { Self.returnToForeground() }
            let rig = Rig(operations: operations, readers: readers, runtime: runtime, state: state, view: view, run: run)

            for variant in Variant.allCases {
                // The Pencil hand-off a view replacement does is first: it
                // leaves the view's own owner as it found it.
                try await play("edge exit and re-entry", variant, rig, checking: { trace in
                    trace.entries == 2 ? nil : "expected two entries into range, got \(trace.entries): \(trace.text)"
                }) { variant in
                    if variant == .touch {
                        rig.run.perform(.move(Self.pose(32767, inside: false)))
                        #expect(state.phase == .out)
                        try await Task.sleep(for: .milliseconds(100))
                        rig.run.perform(.move(Self.pose(20000, force: 0.5)))
                    } else {
                        rig.run.perform(.hover(Self.pose(32767, distance: 0.3, inside: false)))
                        #expect(state.phase == .out)
                        try await Task.sleep(for: .milliseconds(100))
                        rig.run.perform(.hover(Self.pose(20000, distance: 0.3)))
                    }
                    try await Task.sleep(for: .milliseconds(100))
                    try await finish(variant, rig)
                }

                try await play("hover end", variant, rig) { variant in
                    rig.run.perform(.hoverEnd)
                    #expect(state.phase == (variant == .hover ? .out : .contact))
                    try await Task.sleep(for: .milliseconds(100))
                    if variant == .touch { rig.run.perform(.up(nil)) }
                }

                try await play("cancel", variant, rig) { variant in
                    rig.run.perform(.cancel)
                    try await Task.sleep(for: .milliseconds(100))
                    try await finish(variant, rig)
                }

                // The iPad's Pencil setting on (the application acts) and off.
                try await play("double tap on", variant, rig, checking: { trace in
                    trace.sawEraser ? nil : "no eraser after the double tap: \(trace.text)"
                }) { variant in
                    rig.run.perform(.tap(.application))
                    try await Task.sleep(for: .milliseconds(100))
                    if variant == .touch {
                        // The tool changes at the next lift.
                        rig.run.perform(.up(nil))
                        try await Task.sleep(for: .milliseconds(100))
                    }
                    rig.run.perform(.hoverEnd)
                    try await Task.sleep(for: .milliseconds(100))
                    rig.run.perform(.tap(.application))
                }
                #expect(!state.eraserMode, "double tap on \(variant.rawValue): the tool stayed the eraser")
                for action in [GuestPencilAction.ignore, .systemShortcut] {
                    try await play("double tap off (\(action))", variant, rig, checking: { trace in
                        trace.sawEraser ? "the eraser came with the setting off: \(trace.text)" : nil
                    }) { variant in
                        rig.run.perform(.tap(action))
                        try await Task.sleep(for: .milliseconds(100))
                        try await finish(variant, rig)
                    }
                }
                try await play("squeeze on", variant, rig, checking: { trace in
                    let held = variant == .hover ? "Pb" : "Ptb"
                    let released = variant == .hover ? "P" : "Pt"
                    let changed = zip(trace.labels, trace.labels.dropFirst()).contains { $0 == held && $1 == released }
                    return changed ? nil : "no barrel button release in range: \(trace.text)"
                }) { variant in
                    rig.run.perform(.squeeze(.began, .application))
                    try await rig.whileHeld(variant, run: rig.run, at: 13000) {
                        try await Task.sleep(for: .milliseconds(150))
                    }
                    try rig.requireHeld(variant)
                    rig.run.perform(.squeeze(.ended, .application))
                    try await Task.sleep(for: .milliseconds(100))
                    try await finish(variant, rig)
                }
                try await play("squeeze off", variant, rig, checking: { trace in
                    trace.sawButton ? "the button came with the setting off: \(trace.text)" : nil
                }) { variant in
                    rig.run.perform(.squeeze(.began, .ignore))
                    try await rig.whileHeld(variant, run: rig.run, at: 13000) {
                        try await Task.sleep(for: .milliseconds(150))
                    }
                    try rig.requireHeld(variant)
                    rig.run.perform(.squeeze(.ended, .ignore))
                    try await Task.sleep(for: .milliseconds(100))
                    try await finish(variant, rig)
                }
                // The squeeze is still down when the Pencil is let go of.
                try await play("squeeze held at the release", variant, rig, checking: { trace in
                    let held = variant == .hover ? "Pb" : "Ptb"
                    return Array(trace.labels.suffix(2)) == [held, "-"]
                        ? nil : "the held button did not go straight to neutral: \(trace.text)"
                }) { variant in
                    rig.run.perform(.squeeze(.began, .application))
                    try await rig.whileHeld(variant, run: rig.run, at: 13000) {
                        try await Task.sleep(for: .milliseconds(150))
                    }
                    try rig.requireHeld(variant)
                    #expect(state.button)
                    state.release()
                    #expect(state.phase == .out)
                    #expect(!state.button)
                }

                // Far more samples than the guest's queue holds, with the tip
                // down (or the Pencil hovering) and the end after them.
                try await play("overflow", variant, rig) { variant in
                    let count = 3000
                    for step in 0..<count {
                        let x = 14000 + Double(step) * 4
                        rig.run.perform(variant == .touch
                            ? .move(Self.pose(x, force: 0.5)) : .hover(Self.pose(x, distance: 0.3)))
                    }
                    try await rig.whileHeld(variant, run: rig.run, at: 14000 + Double(count - 1) * 4) {
                        try await Task.sleep(for: .milliseconds(1500))
                    }
                    try rig.requireHeld(variant)
                    try await finish(variant, rig)
                }

                // A display mode change releases it.
                try await play("display mode change", variant, rig) { variant in
                    let size = try await rig.whileHeld(variant, run: rig.run, at: 13000) {
                        try await operations.shell("wm size", limit: .seconds(15)).text
                    }
                    let sizes = size.matches(of: #/([0-9]+)x([0-9]+)/#)
                    let pixels = try #require(sizes.last, "wm size: \(size)")
                    try rig.requireHeld(variant)
                    rig.view.setGuestDisplay(
                        width: UInt32(try #require(Int(pixels.1))), height: UInt32(try #require(Int(pixels.2))))
                    #expect(state.phase == .out)
                }

                // A view replaced with overlapping lifetimes: the new view
                // takes the state before the old one lets go.
                try await play("view replacement", variant, rig, checking: { trace in
                    trace.entries == 2 ? nil : "expected the old hold and the new one, got \(trace.text)"
                }) { variant in
                    let device = try #require(MTLCreateSystemDefaultDevice(), "no Metal device")
                    let second = GuestMetalView(frame: .zero, device: device)
                    second.stylus = state
                    #expect(state.phase == .out)
                    let secondRun = try #require(second.scriptedStylusRun())
                    try await Task.sleep(for: .milliseconds(150))
                    secondRun.perform(.hover(Self.pose(18000, distance: 0.3)))
                    if variant == .touch {
                        secondRun.perform(.down(Self.pose(18000, force: 0.5)))
                    }
                    try rig.requireHeld(variant)
                    // The old view lets go late: its token is retired, so
                    // neither this nor what it still calls ends the new hold.
                    rig.view.stylus = nil
                    rig.run.perform(.hoverEnd)
                    rig.run.perform(.up(nil))
                    rig.run.perform(.cancel)
                    try rig.requireHeld(variant)
                    try await rig.whileHeld(variant, run: secondRun, at: 18000) {
                        try await Task.sleep(for: .milliseconds(100))
                        try await rig.readers.collect()
                    }
                    let middle = Trace(rig.readers.stylus)
                    #expect(
                        !middle.final.isNeutral && (variant == .hover ? middle.final.pen : middle.final.tip),
                        "view replacement \(variant.rawValue): the old view ended the new one's hold: \(middle.text)")
                    try rig.requireHeld(variant)
                    second.stylus = nil
                    #expect(state.phase == .out)
                    try rig.retake()
                }

                // A view that leaves its window lets go of what it held: a test's
                // own display view takes the state, holds the Pencil, and is
                // taken out of the window.
                try await play("view leaves its window", variant, rig, checking: { trace in
                    trace.entries == 2 ? nil : "expected the old hold and the new one, got \(trace.text)"
                }) { variant in
                    let window = try #require(firstWindow(), "no window")
                    let device = try #require(MTLCreateSystemDefaultDevice(), "no Metal device")
                    let second = GuestMetalView(frame: CGRect(x: 0, y: 0, width: 80, height: 80), device: device)
                    window.addSubview(second)
                    second.stylus = state
                    #expect(state.phase == .out)
                    let secondRun = try #require(second.scriptedStylusRun())
                    try await Task.sleep(for: .milliseconds(150))
                    secondRun.perform(.hover(Self.pose(18000, distance: 0.3)))
                    if variant == .touch { secondRun.perform(.down(Self.pose(18000, force: 0.5))) }
                    try rig.requireHeld(variant)
                    second.removeFromSuperview()
                    #expect(state.phase == .out)
                    try await Task.sleep(for: .milliseconds(300))
                    try await rig.readers.collect()
                    let middle = Trace(rig.readers.stylus)
                    #expect(
                        middle.final.isNeutral && middle.entries == 2,
                        "view leaves its window \(variant.rawValue): the hold went on after the view left: \(middle.text)")
                    second.stylus = nil
                    try rig.retake()
                }

                // The application goes behind the system's own screens (the app
                // switcher, Control Center) and comes back.
                try await play("resign active", variant, rig) { _ in
                    let center = NotificationCenter.default
                    center.post(name: UIApplication.willResignActiveNotification, object: UIApplication.shared)
                    #expect(state.phase == .out)
                    // UIKit may still report a hover change after the resign: the
                    // application is not the active one, so it goes nowhere.
                    rig.run.perform(.hover(Self.pose(21000, distance: 0.3)))
                    try await Task.sleep(for: .milliseconds(200))
                    #expect(state.phase == .out, "resign active: a hover change after the resign took the guest: \(state.phase)")
                    rig.run.perform(.hoverEnd)
                    try await Task.sleep(for: .milliseconds(1300))
                    center.post(name: UIApplication.didBecomeActiveNotification, object: UIApplication.shared)
                    #expect(await eventually { state.isActive }, "resign active: the stylus stayed inactive")
                }

                // Background, which pauses the guest, and the return.
                try await play("background and return", variant, rig) { _ in
                    Self.leave()
                    #expect(state.phase == .out)
                    try await Task.sleep(for: .seconds(8))
                    Self.returnToForeground()
                    // The application is back and the guest's resume may not have
                    // run: its input ring is off until then, and a stroke drawn
                    // now would be discarded with it. The stylus is open only
                    // while the guest is awake, and a stroke before that is
                    // nobody's.
                    let early = state.isActive
                    #expect(!early || runtime.pause.guestIsAwake, "return: the stylus is open while the guest is not awake")
                    if !early {
                        rig.run.perform(.down(Self.pose(15000, force: 0.5)))
                        rig.run.perform(.up(nil))
                        #expect(state.phase == .out, "return: a stroke before the guest was awake took the stylus: \(state.phase)")
                    }
                    #expect(await eventually(seconds: 60) { state.isActive }, "return: the stylus stayed inactive")
                    #expect(runtime.pause.guestIsAwake, "return: the stylus is open while the guest is not awake")
                    #expect(await guestAnswers(operations), "return: the guest does not answer")
                }
            }
            #expect(!state.eraserMode)

            // The guest restarts in the same process (Android's own reboot)
            // with the Pencil hovering, and with the tip down: what the host
            // held is gone with the guest, and the new one starts neutral.
            for variant in Variant.allCases {
                let name = "guest reboot \(variant.rawValue)"
                try await readers.collect()
                readers.take()
                try await hold(variant, rig)
                try await rig.whileHeld(variant, run: rig.run, at: 13000) {
                    _ = try await readers.collect()
                }
                let before = Trace(readers.take().stylus)
                #expect(variant == .hover ? before.sawProximity : before.sawContact, "\(name): \(before.text)")
                try await rig.whileHeld(variant, run: rig.run, at: 13000) {
                    await readers.end()
                }
                try rig.requireHeld(variant)
                _ = try? await operations.shell("reboot", limit: .seconds(10))
                func booted() async -> Bool? {
                    guard let result = try? await operations.shell("getprop sys.boot_completed", limit: .seconds(5))
                    else { return nil }
                    return result.text.trimmingCharacters(in: .whitespacesAndNewlines) == "1"
                }
                _ = await eventually(seconds: 90) { await booted() != true }
                #expect(await eventually(seconds: 300) { await booted() == true }, "\(name): the guest did not come back")
                #expect(state.phase == .out, "\(name): the state is \(state.phase) after the restart")
                #expect(await eventually(seconds: 120) { state.isActive }, "\(name): the stylus stayed inactive")
                if let current = displayViews().first, current !== rig.view {
                    rig.view = current
                    rig.run = try #require(current.scriptedStylusRun())
                }
                // The new guest's stylus: neutral, listed again, and usable.
                let stylusNode = try await node(named: Self.stylusName, operations)
                let touchNode = try await node(named: Self.touchscreenName, operations)
                let listing = try await operations.shell("getevent -p -l", limit: .seconds(15)).text
                let device = try #require(
                    listing.components(separatedBy: "add device ").dropFirst()
                        .first { $0.contains("\"\(Self.stylusName)\"") })
                let levels = device.components(separatedBy: "\n")
                    .filter { $0.contains("ABS_PRESSURE") || $0.contains("ABS_DISTANCE") }
                #expect(levels.allSatisfy { $0.contains("value 0,") }, "\(name): not neutral after the restart: \(levels)")
                try await readers.begin(stylusNode: stylusNode, touchNode: touchNode)
                rig.run.perform(.hover(Self.pose(9000, distance: 0.2)))
                try await Task.sleep(for: .milliseconds(150))
                rig.run.perform(.hoverEnd)
                try await Task.sleep(for: .milliseconds(100))
                Self.finger(down: true)
                try await Task.sleep(for: .milliseconds(80))
                Self.finger(down: false)
                try await Task.sleep(for: .milliseconds(600))
                try await readers.collect()
                let after = readers.take()
                let trace = Trace(after.stylus)
                let fingers = Fingers(after.touch)
                print("STYLUS_D4|\(name)|before \(before.text)|after the restart \(trace.text)|final \(trace.final)|finger BTN_TOUCH \(fingers.tips)")
                #expect(trace.labels == ["P", "-"], "\(name): the Pencil after the restart: \(trace.text)")
                #expect(fingers.tips == [1, 0], "\(name): the finger's tap: \(fingers.tips)")
            }
        }
    }
}
#endif
