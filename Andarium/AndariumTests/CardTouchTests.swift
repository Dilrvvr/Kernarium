// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// What VoiceOver finds under a finger on a card over Android's picture: the card, not Android's screen, though the
/// screen is read first. The run is the application's own root with the key bar up, as it always is while VoiceOver
/// runs, and the question is UIKit's accessibility hit test, the one VoiceOver asks. SwiftUI publishes its elements
/// only while application accessibility is on (`KeyBarAccessibilityTests`).
@MainActor
@Suite(.serialized)
struct CardTouchTests {
    enum Card: CaseIterable, Sendable {
        case faceID, network, graphics, heat, camera

        @MainActor func show(on model: AppModel) {
            switch self {
            case .faceID:
                model.faceIDRequestArrived(.scan)
                model.faceID.request?.stage = .notRecognized
            case .network: model.previewNetworkNotice(.cellular)
            case .graphics: model.previewGraphicsNotice()
            case .heat: model.previewThermalNotice()
            case .camera: model.previewCameraNotice()
            }
        }

        var identifier: String {
            switch self {
            case .faceID: "faceid-banner"
            case .network: "network-notice"
            case .graphics: "graphics-notice"
            case .heat: "thermal-notice"
            case .camera: "camera-notice"
            }
        }
    }

    /// A run on a phone, with the key bar up, in the test's window.
    private final class Run {
        let model: AppModel
        let lease: HostWindow.Lease

        init(readerOn: Bool = false, turn: AndroidTurn = .upright) async throws {
            let host = HostDevice(
                name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
                freeStorageBytes: 40_000_000_000)
            let system = SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
            model = AppModel(
                guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device,
                createRequirementBytes: 1)
            let driver = StubDriver(plan: .normal)
            let talkBack = ScreenReader.services[0]
            driver.screenReaderState = ScreenReaderState(
                installedService: talkBack, enabledServices: readerOn ? [talkBack] : [])
            model.driver = driver
            model.voiceOverRunning = { true }
            model.refreshPlan()
            model.start(.normal)
            model.finishBoot(model.bootKind(.normal))
            model.followVoiceOver()
            model.followRunForKeyBar()
            model.shownAndroidTurn = turn
            await model.refreshScreenReader()
            model.session.reader.card = nil
            lease = try await HostWindow.take()
            lease.window.rootViewController = AndariumHostingController(
                rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
            lease.window.layoutIfNeeded()
        }

        var elements: [NSObject] {
            guard let root = lease.window.rootViewController?.view else { return [] }
            return ScreenTree.distinctNodes(in: root).filter(\.isAccessibilityElement)
        }

        var display: GuestDisplayElement? { elements.lazy.compactMap { $0 as? GuestDisplayElement }.first }

        /// SwiftUI's own nodes have the identifier without conforming to `UIAccessibilityIdentification`.
        private static func identifier(of node: NSObject) -> String? {
            guard node.responds(to: #selector(getter: UIAccessibilityIdentification.accessibilityIdentifier)) else {
                return nil
            }
            return node.value(forKey: "accessibilityIdentifier") as? String
        }

        /// The card's container and its elements, once the card is up and at rest.
        func parts(of card: Card) async -> (frame: CGRect, parts: [NSObject])? {
            guard let root = lease.window.rootViewController?.view else { return nil }
            var last = CGRect.null
            return await ScreenTree.eventually {
                let container = ScreenTree.first(in: root) { Self.identifier(of: $0) == card.identifier }
                guard let container else { return nil }
                let parts = ScreenTree.distinctNodes(in: container).filter(\.isAccessibilityElement)
                let frame = parts.reduce(CGRect.null) { $0.union($1.accessibilityFrame) }
                defer { last = frame }
                return parts.count > 1 && frame == last ? (frame, parts) : nil
            }
        }

        /// What VoiceOver finds at a point of the screen.
        func touched(_ screenPoint: CGPoint) -> NSObject? {
            let window = lease.window
            let point = window.convert(screenPoint, from: window.screen.coordinateSpace)
            return window.accessibilityHitTest(point, event: nil) as? NSObject
        }
    }

    private static func centre(_ frame: CGRect) -> CGPoint { CGPoint(x: frame.midX, y: frame.midY) }

    /// Every element of `card` is what a finger on it finds.
    private func expectTheCardIsTouched(_ card: Card, _ run: Run, _ said: String) async throws {
        let (_, parts) = try #require(
            await run.parts(of: card), "\(said): no card: is ApplicationAccessibilityEnabled set?")
        for part in parts {
            let found = run.touched(Self.centre(part.accessibilityFrame))
            #expect(
                found?.accessibilityLabel == part.accessibilityLabel
                    && found?.accessibilityFrame == part.accessibilityFrame,
                "\(said): “\(part.accessibilityLabel ?? "")” is found as “\(found?.accessibilityLabel ?? "nothing")”")
        }
    }

    @Test(arguments: Card.allCases)
    func aFingerOnACardFindsTheCard(_ card: Card) async throws {
        let run = try await Run()
        defer { run.lease.give() }
        card.show(on: run.model)
        try await expectTheCardIsTouched(card, run, "\(card)")
        // Android's screen is there beside the card, and still before the keys and the card in the reading order.
        let display = try #require(run.display)
        let foot = CGPoint(x: display.accessibilityFrame.midX, y: display.accessibilityFrame.maxY - 20)
        #expect(run.touched(foot) === display)
        let order = run.elements.map(\.accessibilityLabel)
        #expect(order.first == display.accessibilityLabel, "\(card): read in the order \(order)")
    }

    @Test(arguments: [AndroidTurn.left, .right, .upsideDown])
    func aFingerOnACardFindsItWithAndroidTurned(_ turn: AndroidTurn) async throws {
        let run = try await Run(turn: turn)
        defer { run.lease.give() }
        Card.faceID.show(on: run.model)
        try await expectTheCardIsTouched(.faceID, run, "\(turn)")
    }

    /// While Android's screen reader is on VoiceOver takes every touch in the display's frame, whatever is over it:
    /// the frame leaves the cards out while one is up, and is the whole display again after it.
    @Test(arguments: [AndroidTurn.upright, .left, .right, .upsideDown])
    func androidsScreenReaderLeavesTheCardsTheirTouches(_ turn: AndroidTurn) async throws {
        let run = try await Run(readerOn: true, turn: turn)
        defer { run.lease.give() }
        let whole = try #require(await ScreenTree.eventually { run.display?.accessibilityFrame })
        #expect(run.display?.accessibilityTraits == .allowsDirectInteraction)
        Card.faceID.show(on: run.model)
        let (card, _) = try #require(await run.parts(of: .faceID), "no card")
        let beside = await ScreenTree.eventually { () -> CGRect? in
            guard let frame = run.display?.accessibilityFrame, frame != whole else { return nil }
            return frame
        }
        let frame = try #require(beside, "the display's frame stayed \(whole) under the card at \(card)")
        #expect(!frame.intersects(card), "the display's \(frame) is under the card at \(card)")
        #expect(frame.width * frame.height > whole.width * whole.height / 2, "the display kept \(frame) of \(whole)")
        try await expectTheCardIsTouched(.faceID, run, "reader on, \(turn)")
        run.model.faceID.request = nil
        #expect(
            await ScreenTree.eventually { run.display?.accessibilityFrame == whole ? true : nil } == true,
            "the display did not get its frame back")
    }
}
