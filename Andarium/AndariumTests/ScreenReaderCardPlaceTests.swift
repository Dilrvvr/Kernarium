// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The card that asks about a screen reader, on the places a folding iPhone
/// gives it: at the largest ordinary text size, in both width classes, with
/// either title and with the reason of a reader that did not start, every text
/// and answer of it lies inside the place the card keeps to, the half where
/// the display is bent and the window otherwise. A card that did not fit would
/// need a scroll view (`ScreenReaderCard`). One case does not fit yet and is a
/// known issue here: a card with a reason, at compact width and the largest
/// size, on the turned, bent display.
@MainActor
@Suite(.serialized)
struct ScreenReaderCardPlaceTests {
    struct Setup: Sendable, CustomStringConvertible {
        var pose: FoldSessionHostingTests.Pose
        var regular: Bool
        var recorded: Bool
        /// The recorded reader did not start: the card asks about TalkBack,
        /// says why and offers Try Again.
        var missed = false
        var description: String {
            "\(pose), \(regular ? "regular" : "compact") width, \(recorded && !missed ? "generic" : "TalkBack") title"
                + (missed ? " after a miss" : "")
        }
    }

    private static let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private static let system = SystemInfo(
        version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
    private static let reader = "com.example.reader/com.example.reader.Service"

    private static func model() -> AppModel {
        AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
    }

    /// Every accessibility node under `root`, as VoiceOver's focus and actions
    /// reach them: the views' own, then the elements they hold.
    private static func nodes(in root: UIView) -> [NSObject] {
        var found: [NSObject] = []
        func walk(_ node: NSObject, depth: Int) {
            guard depth < 12 else { return }
            if !ScreenTree.isUnreadImage(node) { found.append(node) }
            let count = node.accessibilityElementCount()
            if count != NSNotFound, count > 0 {
                for index in 0..<count {
                    if let child = node.accessibilityElement(at: index) as? NSObject { walk(child, depth: depth + 1) }
                }
            }
        }
        func walkViews(_ view: UIView) {
            walk(view, depth: 0)
            for subview in view.subviews { walkViews(subview) }
        }
        walkViews(root)
        return found
    }

    static let setups: [Setup] = FoldSessionHostingTests.Pose.allCases.flatMap { pose in
        [false, true].flatMap { regular in
            [false, true].map { Setup(pose: pose, regular: regular, recorded: $0) }
                + [Setup(pose: pose, regular: regular, recorded: true, missed: true)]
        }
    }

    @Test(arguments: setups)
    func theCardLiesInsideItsPlaceAtTheLargestOrdinaryTextSize(_ setup: Setup) async throws {
        for size in [DynamicTypeSize.large, .xxxLarge] {
            let model = Self.model()
            model.fold = setup.pose.reading
            if setup.recorded {
                model.guest?.screenReader = ScreenReaderChoices(lastReaders: [Self.reader])
            }
            if setup.missed {
                model.session.reader.recordedMissed = true
                model.session.reader.cardFailure = ScreenReaderWords.didntStart
            }
            #expect(model.screenReaderCardTitle
                == ScreenReaderWords.askTitle(offeringOwnReader: setup.recorded && !setup.missed))
            let lease = try await HostWindow.take()
            defer { lease.give() }
            let container = UIViewController()
            lease.window.rootViewController = container
            let host = UIHostingController(
                rootView: ScreenReaderCard(card: .ask).environment(model).environment(\.dynamicTypeSize, size)
                    .environment(\.horizontalSizeClass, setup.regular ? .regular : .compact))
            host.safeAreaRegions = []
            container.addChild(host)
            let holder = UIView(frame: setup.pose.reading.window)
            container.view.addSubview(holder)
            host.view.frame = holder.bounds
            holder.addSubview(host.view)
            host.didMove(toParent: container)
            defer {
                host.willMove(toParent: nil)
                host.view.removeFromSuperview()
                host.removeFromParent()
                holder.removeFromSuperview()
            }
            try await Task.sleep(for: .milliseconds(700))
            host.view.layoutIfNeeded()
            let place = FoldHalves(setup.pose.reading)?.card ?? setup.pose.reading.window
            let shown = FoldSessionHostingTests.labelled(in: host.view, relativeTo: holder)
            let turnOn = setup.missed ? ScreenReaderWords.tryAgain : ScreenReaderWords.turnOn
            var expected = [turnOn, ScreenReaderWords.notNow, ScreenReaderWords.dontAskAgain]
            if setup.missed { expected.append(ScreenReaderWords.didntStart.keepingTogether) }
            for answer in expected {
                #expect(shown.contains { $0.label == answer }, "\(setup), \(size): no \(answer) among \(shown.map(\.label))")
            }
            func expectAllInside() {
                for text in shown where text.frame.width > 1 {
                    #expect(place.insetBy(dx: -1, dy: -1).contains(text.frame),
                            "\(setup), \(size): \(text.label) is at \(text.frame), outside \(place)")
                }
            }
            if setup.missed, setup.pose == .turnedBook, !setup.regular, size == .xxxLarge {
                // Any failure's reason makes the card that tall.
                withKnownIssue("The card with a reason is taller than the lower half") { expectAllInside() }
            } else {
                expectAllInside()
            }
        }
    }

    @Test func theAccessibilityEscapeActionOfTheCardAnswersAsNotNow() async throws {
        let model = Self.model()
        model.session.reader.card = .ask
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let container = UIViewController()
        lease.window.rootViewController = container
        let host = UIHostingController(rootView: ScreenReaderCard(card: .ask).environment(model))
        container.addChild(host)
        container.view.addSubview(host.view)
        host.view.frame = lease.window.bounds
        host.didMove(toParent: container)
        defer {
            host.willMove(toParent: nil)
            host.view.removeFromSuperview()
            host.removeFromParent()
        }
        try await Task.sleep(for: .milliseconds(700))
        host.view.layoutIfNeeded()
        // VoiceOver's two-finger scrub is performed on the element in focus
        // or the first one above it that takes it: the card's own.
        let handled = Self.nodes(in: host.view).first { $0.accessibilityPerformEscape() }
        #expect(handled != nil, "no node of the card performs the escape action")
        #expect(model.session.reader.card == nil)
        #expect(model.session.reader.declined)
        #expect(model.screenReaderChoices.cardDeclined == false)
    }
}
