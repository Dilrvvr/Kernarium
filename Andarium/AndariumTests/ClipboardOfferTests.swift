// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The card over the session that offers a copy made on this device (`ClipboardOffer.swift`): it shows, is told to
/// VoiceOver once, goes by itself after `ClipboardOffer.lingerFor` (never while VoiceOver or Switch Control runs), is
/// replaced by the next copy's card, and goes with a close, a tap or the run. Its Paste control is never moved,
/// covered or clipped by the notices around it.
@MainActor
struct ClipboardOfferTests {
    private func setup(voiceOver: Bool = false, switchControl: Bool = false) -> (
        model: AppModel, pace: ClipboardNoticePace
    ) {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let pace = ClipboardNoticePace()
        pace.attach(to: model)
        model.voiceOverRunning = { voiceOver }
        model.switchControlRunning = { switchControl }
        return (model, pace)
    }

    /// The notices over the top of a running session in `lease`'s window, as the session stacks them, `width` by
    /// `height` points, with a card that offers a copy.
    private func host(
        _ model: AppModel, in lease: HostWindow.Lease, width: CGFloat = 390, height: CGFloat? = nil,
        textSize: DynamicTypeSize = .large
    ) -> UIViewController {
        model.phase = .running(.normal)
        model.clipboardPaste = StillPaste()
        let controller = UIHostingController(
            rootView: Color.clear.overlay(alignment: .top) { SessionNoticesOverlay() }
                .frame(width: width, height: height).environment(model).dynamicTypeSize(textSize))
        lease.window.rootViewController = controller
        model.offerClipboardPaste()
        return controller
    }

    private func control(_ controller: UIViewController) -> ClipboardPasteTarget? {
        controller.view.layoutIfNeeded()
        var views: [UIView] = [controller.view]
        while let view = views.popLast() {
            if let target = view as? ClipboardPasteTarget { return target }
            views += view.subviews
        }
        return nil
    }

    /// The Paste control once it has the system's size, which arrives after it is in the window: the place it is in
    /// is the one after that.
    private func settledControl(_ controller: UIViewController) async throws -> ClipboardPasteTarget {
        for _ in 0..<200 where control(controller)?.measured.width ?? 0 == 0 {
            try await Task.sleep(for: .milliseconds(10))
        }
        try await Task.sleep(for: .seconds(1))
        return try #require(control(controller), "the card has no Paste control")
    }

    /// The Paste control neither moves nor is made again while the offer is up, whatever notices arrive: a tap on a
    /// control that moves is one iOS asks permission for.
    @Test(.timeLimit(.minutes(1))) func noticesThatArriveLaterLeaveThePasteControlWhereItIs() async throws {
        let (model, _) = setup()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = host(model, in: lease)
        let first = try await settledControl(controller)
        let place = first.convert(first.bounds, to: nil)
        #expect(place.height > 0 && place.width > 0)
        model.previewGraphicsNotice()
        model.previewNetworkNotice(.wifi)
        model.previewThermalNotice()
        try await Task.sleep(for: .seconds(1))
        let later = try #require(control(controller))
        #expect(later === first, "the control was made again")
        #expect(later.convert(later.bounds, to: nil) == place)
    }

    /// A notice slides in from above its place, and out the same way, over where the card is. The card draws on top
    /// of it: a tap on a control that something covers is one iOS asks permission for. So the card's lower half is
    /// drawn the same all the while.
    @Test(.timeLimit(.minutes(1))) func aNoticeThatSlidesBelowThePasteCardNeverDrawsOverIt() async throws {
        let (model, _) = setup()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = host(model, in: lease)
        let control = try await settledControl(controller)
        let place = control.convert(control.bounds, to: lease.window)
        // The card around the control's lower half, clear of the card's round corners.
        let inCard = CGRect(x: place.minX - 150, y: place.midY, width: 150 + place.width, height: place.height / 2 + 9)
        let below = inCard.offsetBy(dx: 0, dy: inCard.height + 20)
        let card = pixels(of: lease.window, in: inCard)
        let empty = pixels(of: lease.window, in: below)
        #expect(pixels(of: lease.window, in: inCard) == card, "the card does not draw the same twice")
        var worst = 0
        var arrived = false
        for step in [{ model.previewThermalNotice() }, { model.dismissThermalNotice() }] {
            step()
            let end = ContinuousClock.now + .milliseconds(600)
            while ContinuousClock.now < end {
                worst = max(worst, differences(pixels(of: lease.window, in: inCard), card))
                arrived = arrived || differences(pixels(of: lease.window, in: below), empty) > 0
                try await Task.sleep(for: .milliseconds(4))
            }
        }
        #expect(arrived, "no notice was drawn below the card: the test saw nothing")
        #expect(worst == 0, "a notice drew over the card")
    }

    /// In a window too short for the notices the column scrolls, and the card stays above it, whole: iOS refuses a
    /// Paste control that is partly clipped.
    @Test(.timeLimit(.minutes(1))) func inAShortWindowThePasteControlIsWholeAboveTheScrollingNotices() async throws {
        for textSize in [DynamicTypeSize.large, .xxxLarge] {
            let (model, _) = setup()
            let lease = try await HostWindow.take()
            defer { lease.give() }
            let controller = host(model, in: lease, width: 500, height: 200, textSize: textSize)
            model.previewGraphicsNotice()
            model.previewNetworkNotice(.wifi)
            model.previewThermalNotice()
            let control = try await settledControl(controller)
            let place = control.convert(control.bounds, to: lease.window)
            var views: [UIView] = [controller.view]
            var scrolling: UIScrollView?
            while let view = views.popLast() {
                if let found = view as? UIScrollView { scrolling = found }
                views += view.subviews
            }
            let column = try #require(scrolling, "the notices fit: the window is not short (\(textSize))")
            #expect(!control.isDescendant(of: column), "the card scrolls with the notices (\(textSize))")
            #expect(!control.isHidden && place.height > 0 && place.width > 0)
            var ancestor = control.superview
            while let view = ancestor {
                if view.clipsToBounds {
                    #expect(view.convert(view.bounds, to: lease.window).contains(place), "clipped (\(textSize))")
                }
                ancestor = view.superview
            }
            #expect(lease.window.bounds.contains(place))
        }
    }

    /// The pixels of `area` of the window as it is on screen now.
    private func pixels(of window: UIWindow, in area: CGRect) -> [UInt8] {
        let format = UIGraphicsImageRendererFormat()
        format.scale = 1
        format.preferredRange = .standard
        let image = UIGraphicsImageRenderer(bounds: area.integral, format: format).image { _ in
            _ = window.drawHierarchy(in: window.bounds, afterScreenUpdates: false)
        }
        guard let drawn = image.cgImage else { return [] }
        var bytes = [UInt8](repeating: 0, count: drawn.width * drawn.height * 4)
        bytes.withUnsafeMutableBytes { buffer in
            CGContext(
                data: buffer.baseAddress, width: drawn.width, height: drawn.height, bitsPerComponent: 8,
                bytesPerRow: drawn.width * 4, space: CGColorSpaceCreateDeviceRGB(),
                bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)?
                .draw(drawn, in: CGRect(x: 0, y: 0, width: drawn.width, height: drawn.height))
        }
        return bytes
    }

    private func differences(_ one: [UInt8], _ other: [UInt8]) -> Int {
        one.count == other.count ? zip(one, other).reduce(0) { $0 + (abs(Int($1.0) - Int($1.1)) > 3 ? 1 : 0) } : .max
    }

    @Test func theCardShowsIsToldOnceAndStaysForEightSeconds() async {
        let (model, pace) = setup()
        #expect(model.clipboardOffer == nil)
        model.offerClipboardPaste()
        #expect(model.clipboardOffer != nil)
        #expect(pace.told == [ClipboardWords.offerAnnouncement])
        #expect(await ClipboardNoticePace.until { pace.waits.count == 1 })
        #expect(pace.waits == [.seconds(8)], "the stay is the one constant")
    }

    @Test func theCardGoesByItselfWhenItsTimeEnds() async {
        let (model, pace) = setup()
        model.offerClipboardPaste()
        #expect(await ClipboardNoticePace.until { pace.waits.count == 1 })
        pace.release(0)
        #expect(await ClipboardNoticePace.until { model.clipboardOffer == nil })
    }

    @Test func aNewCopyBringsACardOfItsOwnAndTheEarlierTimeDoesNotTakeItAway() async {
        let (model, pace) = setup()
        model.offerClipboardPaste()
        let first = model.clipboardOffer
        #expect(await ClipboardNoticePace.until { pace.waits.count == 1 })
        model.offerClipboardPaste()
        let second = model.clipboardOffer
        #expect(second != nil)
        #expect(second != first, "a fresh card, and so a fresh control: iOS refuses one made before")
        #expect(await ClipboardNoticePace.until { pace.waits.count == 2 })
        pace.release(0)
        try? await Task.sleep(for: .milliseconds(30))
        #expect(model.clipboardOffer == second, "the first card's time ended: the second has its own whole time")
        pace.release(1)
        #expect(await ClipboardNoticePace.until { model.clipboardOffer == nil })
    }

    @Test func aCardThatReplacesOneJustSaidIsNotSaidAgain() async throws {
        let (model, pace) = setup(voiceOver: true)
        model.offerClipboardPaste()
        let first = model.clipboardOffer
        model.offerClipboardPaste()
        #expect(model.clipboardOffer != first, "the control is fresh")
        #expect(pace.told == [ClipboardWords.offerAnnouncement], "the second card is the same news")
        // A card that was closed or pasted was touched: the next one is new.
        model.endClipboardOffer()
        model.offerClipboardPaste()
        #expect(pace.told == [ClipboardWords.offerAnnouncement, ClipboardWords.offerAnnouncement])
        // And so is one that comes after the time, though the card it replaces was never touched, and a
        // replacement said or not counts from the last time VoiceOver was told.
        try await Task.sleep(for: .milliseconds(800))
        model.offerClipboardPaste()
        #expect(pace.told.count == 2)
        try await Task.sleep(for: ClipboardOffer.sayAgainAfter - .milliseconds(700))
        model.offerClipboardPaste()
        #expect(pace.told.count == 3, "the time runs from the words, not from the replacement said without them")
    }

    @Test func underVoiceOverTheCardHasNoTimeAndStaysUntilItIsDismissed() async {
        let (model, pace) = setup(voiceOver: true)
        model.offerClipboardPaste()
        try? await Task.sleep(for: .milliseconds(30))
        #expect(pace.waits.isEmpty, "no time is kept while VoiceOver runs")
        #expect(model.clipboardOffer != nil)
        #expect(pace.told == [ClipboardWords.offerAnnouncement])
        model.endClipboardOffer()
        #expect(model.clipboardOffer == nil)
    }

    @Test func underSwitchControlTheCardHasNoTimeAndStaysUntilItIsDismissed() async {
        let (model, pace) = setup(switchControl: true)
        model.offerClipboardPaste()
        try? await Task.sleep(for: .milliseconds(30))
        #expect(pace.waits.isEmpty, "no time is kept while Switch Control runs")
        #expect(model.clipboardOffer != nil)
        model.endClipboardOffer()
        #expect(model.clipboardOffer == nil)
    }

    @Test func theCloseButtonAndTheEndOfTheRunTakeTheCardAway() async {
        let (model, pace) = setup()
        model.offerClipboardPaste()
        model.endClipboardOffer()
        #expect(model.clipboardOffer == nil)
        model.offerClipboardPaste()
        #expect(await ClipboardNoticePace.until { pace.waits.count == 2 })
        model.endClipboardNotice()
        #expect(model.clipboardOffer == nil, "the run's end takes the card with the notice")
        model.offerClipboardPaste()
        model.runEnded(RunEnd(result: 0), uptimeSeconds: nil)
        #expect(model.clipboardOffer == nil, "the model's run end clears it too")
    }

    /// Open side keys can draw over the Paste control, and iOS asks permission for a tap on a covered one.
    @Test func anOfferClosesTheSideKeys() {
        let (model, _) = setup()
        model.session.sideKeysOpen = true
        model.offerClipboardPaste()
        #expect(!model.session.sideKeysOpen)
    }

    /// A card with no button is a dead one: the control that iOS draws nothing for takes its card with it, and the
    /// next copy's card starts over.
    @Test(.timeLimit(.minutes(1))) func aCardWhoseControlIsUnavailableGoes() async throws {
        let (model, _) = setup()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = host(model, in: lease)
        let first = try await settledControl(controller)
        first.unavailable()
        #expect(model.clipboardOffer == nil)
        model.offerClipboardPaste()
        let second = try await settledControl(controller)
        #expect(second !== first, "a fresh control")
        #expect(model.clipboardOffer != nil)
    }

    /// The card with the system's own control keeps its button once every size check has run: the offer ends only
    /// for a control the system reports no size for.
    @Test(.timeLimit(.minutes(1))) func aCardWithTheSystemsControlOutlastsTheSizeChecks() async throws {
        let (model, _) = setup()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = host(model, in: lease)
        let target = try await settledControl(controller)
        // The checks take two seconds, one of which the settling already waited.
        try await Task.sleep(for: .seconds(2))
        #expect(model.clipboardOffer != nil)
        #expect(control(controller) === target)
        let system = try #require(target.subviews.first as? UIPasteControl)
        #expect(!system.isHidden)
    }

    /// The card's stay is one constant, as the owner's choice of it is pending: eight seconds.
    @Test func theStayIsEightSeconds() {
        #expect(ClipboardOffer.lingerFor == .seconds(8))
    }
}

/// The control of a card that is only measured: nothing taps it.
@MainActor
private final class StillPaste: ClipboardPasting {
    func pasteControlActivated() -> Int? { nil }
    func pasteControlLoading(cancel: @escaping () -> Void) {}
    func pasteControlLoaded(tapNo: Int, body: ClipboardFrame.Body?) {}
}
