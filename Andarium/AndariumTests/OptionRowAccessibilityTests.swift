// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// How VoiceOver finds a row of Home (`OptionRow`) on iOS 26 and iOS 27: one
/// node, read as the note and then the title ("note, title"), or as the title
/// alone where there is no note, and activating it flips the switch. SwiftUI
/// publishes its accessibility elements only while application accessibility
/// is on (the Simulator preference `ApplicationAccessibilityEnabled`), so a
/// run without it fails with that said.
///
/// iOS 26 labels a row with a note by the note alone and keeps the title only
/// as a custom action; the row gives it the label iOS 27 gives.
@MainActor
@Suite(.serialized)
struct OptionRowAccessibilityTests {
    private static let title = "Bluetooth LE"
    private static let hint = "The hint."

    /// What the test's controls were set to.
    private final class Switches {
        var on = false
        var notePresses = 0
    }

    private struct Row: View {
        var note: String?
        var noteIsButton = false
        var language = "en"
        let switches: Switches

        var body: some View {
            OptionRow(
                title: OptionRowAccessibilityTests.title, detail: note,
                detailAction: noteIsButton ? { switches.notePresses += 1 } : nil,
                asset: BluetoothRow.iconAsset
            ) {
                Toggle(OptionRowAccessibilityTests.title, isOn: Binding(get: { switches.on }, set: { switches.on = $0 }))
                    .labelsHidden()
            }
            .accessibilityHint(OptionRowAccessibilityTests.hint)
            .environment(\.locale, Locale(identifier: language))
        }
    }

    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    /// Every accessibility node under `node`.
    private func nodes(in node: NSObject, depth: Int = 0) -> [NSObject] {
        guard depth < 64 else { return [] }
        var children = (node.accessibilityElements ?? []).compactMap { $0 as? NSObject }
        if let view = node as? UIView { children += view.subviews }
        return [node] + children.flatMap { nodes(in: $0, depth: depth + 1) }
    }

    /// The nodes that have a label, once one of them satisfies `expected`, or
    /// after ten seconds.
    private func labelled(
        in controller: UIViewController, until expected: (NSObject) -> Bool
    ) async -> [NSObject] {
        var found: [NSObject] = []
        _ = await eventually {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            found = nodes(in: controller.view).filter { !($0.accessibilityLabel ?? "").isEmpty }
            return found.contains(where: expected)
        }
        return found
    }

    private func hosting<V: View>(_ view: V, in lease: HostWindow.Lease) -> UIHostingController<some View> {
        let controller = UIHostingController(rootView: view.frame(width: 390))
        lease.window.rootViewController = controller
        return controller
    }

    /// The row's one node is a switch with the hint, no custom action is
    /// anything but the title, and activating it flips the switch.
    private func expectOneSwitch(
        _ nodes: [NSObject], label: String, switches: Switches, _ context: String
    ) async {
        #expect(nodes.count == 1, "\(context): the row has \(nodes.map(\.accessibilityLabel)) as nodes")
        guard let node = nodes.first(where: { $0.accessibilityLabel == label }) else {
            Issue.record("\(context): no node is labelled \(label); is ApplicationAccessibilityEnabled on? \(nodes.map(\.accessibilityLabel))")
            return
        }
        #expect(node.isAccessibilityElement, "\(context)")
        #expect(node.accessibilityValue == "0", "\(context)")
        #expect(node.accessibilityTraits.contains(.button), "\(context)")
        #expect(node.accessibilityHint == Self.hint, "\(context): \(node.accessibilityHint ?? "nil")")
        let names = (node.accessibilityCustomActions ?? []).map(\.name)
        #expect(names.allSatisfy { $0 == Self.title }, "\(context): custom actions \(names)")
        #expect(node.accessibilityActivate(), "\(context)")
        #expect(await eventually { switches.on }, "\(context): activating the node did not flip the switch")
    }

    /// The note, in a language's own script, and what joins it to the title in
    /// the label: SwiftUI's own, the ideographic comma in Japanese and Chinese.
    private static let languages: [(language: String, note: String, joint: String)] = [
        ("en", "The note.", ", "),
        ("ja", "\u{8AAC}\u{660E}\u{3067}\u{3059}\u{3002}", "\u{3001}"),
        ("zh-Hans", "\u{8BF4}\u{660E}\u{6587}\u{5B57}\u{3002}", "\u{3001}"),
        ("zh-Hant", "\u{8AAA}\u{660E}\u{6587}\u{5B57}\u{3002}", "\u{3001}"),
    ]

    @Test(arguments: languages)
    func aRowWithANoteIsReadAsTheNoteAndItsTitle(language: String, note: String, joint: String) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let switches = Switches()
        let controller = hosting(Row(note: note, language: language, switches: switches), in: lease)
        let label = "\(note)\(joint)\(Self.title)"
        let found = await labelled(in: controller) { $0.accessibilityLabel == label }
        await expectOneSwitch(found, label: label, switches: switches, language)
    }

    @Test func aRowWithoutANoteIsReadAsItsTitle() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let switches = Switches()
        let controller = hosting(Row(note: nil, switches: switches), in: lease)
        let found = await labelled(in: controller) { $0.accessibilityLabel == Self.title }
        await expectOneSwitch(found, label: Self.title, switches: switches, "no note")
    }

    /// A note that is a button keeps the row's node as it is on iOS 26 and 27:
    /// the node's own activation presses the note, and the switch is flipped
    /// by the custom action named for the title. The label is the note's, so
    /// the title is not read first; that is the node on both versions.
    @Test func aNoteThatIsAButtonIsPressedByTheNodeAndTheSwitchStillFlips() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let switches = Switches()
        let note = "The note."
        let controller = hosting(Row(note: note, noteIsButton: true, switches: switches), in: lease)
        let found = await labelled(in: controller) { ($0.accessibilityLabel ?? "").contains(note) }
        let nodes = found.filter { ($0.accessibilityLabel ?? "").contains(note) }
        try #require(nodes.count == 1, "the row has \(found.map(\.accessibilityLabel)) as nodes")
        let node = nodes[0]
        #expect(node.accessibilityValue == "0")
        #expect(node.accessibilityTraits.contains(.button))
        #expect(node.accessibilityHint == Self.hint)
        #expect(node.accessibilityActivate())
        #expect(await eventually { switches.notePresses == 1 }, "activating the node did not press the note")
        #expect(!switches.on, "pressing the note flipped the switch")
        let flip = try #require(
            node.accessibilityCustomActions?.first { $0.name == Self.title },
            "no custom action is named \(Self.title): \(node.accessibilityCustomActions?.map(\.name) ?? [])")
        #expect(flip.actionHandler?(flip) == true)
        #expect(await eventually { switches.on }, "the custom action did not flip the switch")
        #expect(switches.notePresses == 1)
    }

    // MARK: The rows of Home

    private func model() -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        model.bluetoothReleaseOffers = true
        model.bluetoothLE = .on
        return model
    }

    /// Each row of Capabilities that has a note says the note and then its
    /// name: refused access shows the note, and the row reads as one node.
    @Test func theCapabilityRowsThatHaveANoteAreReadWithTheirTitle() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let refused = model()
        refused.locationAuthorization = .denied
        refused.microphoneState = .denied
        refused.cameraAccess = .denied
        refused.bluetoothAccess = .denied
        let expected = [
            "\(LocationWords.denied), \(LocationWords.title)",
            "\(CapabilityWords.microphoneDenied), Microphone",
            "\(CameraWords.denied), \(CameraWords.title)",
            "\(BluetoothWords.denied), \(BluetoothWords.title)",
        ]
        let controller = hosting(CapabilitiesSection().environment(refused), in: lease)
        let seen = await eventually {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            let now = Set(nodes(in: controller.view).compactMap(\.accessibilityLabel))
            return expected.allSatisfy(now.contains)
        }
        let all = nodes(in: controller.view).compactMap(\.accessibilityLabel)
        #expect(seen, "the section's labels are \(all), not \(expected); is ApplicationAccessibilityEnabled on?")
    }

    /// Root's row says why it is paused before its name.
    @Test func theRootRowThatIsPausedIsReadWithItsTitle() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let paused = model()
        paused.guest?.root.attention = .failedStart
        let expected = "\(RootWords.paused), \(RootWords.rowTitle)"
        let controller = hosting(RootRow().environment(paused), in: lease)
        let found = await labelled(in: controller) { $0.accessibilityLabel == expected }
        #expect(
            found.contains { $0.accessibilityLabel == expected },
            "the row's labels are \(found.map(\.accessibilityLabel)); is ApplicationAccessibilityEnabled on?")
    }
}
