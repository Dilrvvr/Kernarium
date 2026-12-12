// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
import UIKit
import UniformTypeIdentifiers
@testable import Andarium

/// The two places the application meets the device's pasteboard: the adapter the bridge reads and writes through,
/// and the load of one tap of the system's Paste control. The adapter works on a pasteboard of this test's own, so
/// that nothing here touches what the person copied.
@MainActor
@Suite(.serialized)
struct ClipboardDeviceTests {
    private func privatePasteboard() throws -> UIPasteboard {
        let name = UIPasteboard.Name("clipboard-device-tests-\(UUID().uuidString)")
        let pasteboard = try #require(UIPasteboard(name: name, create: true))
        pasteboard.items = []
        return pasteboard
    }

    // MARK: The adapter

    @Test func aWriteIsOneItemWithTheTextAndItsHtmlAndOneChange() throws {
        let pasteboard = try privatePasteboard()
        defer { UIPasteboard.remove(withName: pasteboard.name) }
        let device = SystemPasteboard(pasteboard)
        let before = device.changeCount
        device.write(ClipboardFrame.Body(plain: "hello", html: "<b>hello</b>"), options: .none)
        #expect(device.changeCount == before + 1, "the machine tells its own write by exactly one change")
        #expect(device.numberOfItems == 1)
        #expect(device.hasStrings)
        #expect(device.readText() == ClipboardFrame.Body(plain: "hello", html: "<b>hello</b>"))
    }

    @Test func aWriteWithoutHtmlReadsBackWithoutHtmlAndReplacesWhatWasThere() throws {
        let pasteboard = try privatePasteboard()
        defer { UIPasteboard.remove(withName: pasteboard.name) }
        let device = SystemPasteboard(pasteboard)
        device.write(ClipboardFrame.Body(plain: "first", html: "<i>first</i>"), options: .none)
        device.write(ClipboardFrame.Body(plain: "second"), options: .none)
        #expect(device.numberOfItems == 1)
        #expect(device.readText() == ClipboardFrame.Body(plain: "second"))
    }

    @Test func clearingEmptiesThePasteboardInOneChange() throws {
        let pasteboard = try privatePasteboard()
        defer { UIPasteboard.remove(withName: pasteboard.name) }
        let device = SystemPasteboard(pasteboard)
        device.write(ClipboardFrame.Body(plain: "gone"), options: .none)
        let before = device.changeCount
        device.clear()
        #expect(device.numberOfItems == 0)
        #expect(!device.hasStrings)
        #expect(device.readText() == nil)
        #expect(device.changeCount == before + 1)
    }

    @Test func aSensitiveWriteIsReadableNowAndGoneAfterItsExpiry() async throws {
        let pasteboard = try privatePasteboard()
        defer { UIPasteboard.remove(withName: pasteboard.name) }
        let device = SystemPasteboard(pasteboard)
        device.write(
            ClipboardFrame.Body(plain: "secret"),
            options: ClipboardWriteOptions(localOnly: true, expiresAfterMilliseconds: 400))
        #expect(device.readText()?.plain == "secret")
        var gone = false
        for _ in 0..<100 where !gone {
            try await Task.sleep(for: .milliseconds(50))
            gone = device.numberOfItems == 0
        }
        #expect(gone, "the item outlived its expiry")
    }

    @Test func onlyItemZeroIsRead() throws {
        let pasteboard = try privatePasteboard()
        defer { UIPasteboard.remove(withName: pasteboard.name) }
        let device = SystemPasteboard(pasteboard)
        let text = UTType.utf8PlainText.identifier
        let image = UTType.png.identifier
        pasteboard.setItems([[image: Data([1, 2, 3])], [text: "the second item"]], options: [:])
        #expect(device.hasStrings, "the pasteboard does hold text, in its second item")
        #expect(device.readText() == nil, "the text of another item was read")
        pasteboard.setItems([[text: "the first item"], [text: "the second item"]], options: [:])
        #expect(device.readText() == ClipboardFrame.Body(plain: "the first item"))
    }

    /// UTF-16 data of `text`: with the byte-order mark of its order when `mark`.
    private func utf16(_ text: String, bigEndian: Bool, mark: Bool) -> Data {
        var data = Data(mark ? (bigEndian ? [0xFE, 0xFF] : [0xFF, 0xFE]) : [])
        for unit in text.utf16 {
            let pair = [UInt8(unit >> 8), UInt8(unit & 0xFF)]
            data.append(contentsOf: bigEndian ? pair : pair.reversed())
        }
        return data
    }

    /// What each UTF-16 type holds as its text: a mark decides the order, and with none the external representation
    /// is big-endian and the plain type is the device's own (little-endian on every supported device).
    private func utf16Cases(_ text: String) -> [(type: String, data: Data, why: String)] {
        let external = UTType.utf16ExternalPlainText.identifier
        let plain = UTType.utf16PlainText.identifier
        return [
            (external, utf16(text, bigEndian: true, mark: false), "external, big-endian, no mark"),
            (external, utf16(text, bigEndian: true, mark: true), "external, big-endian, marked"),
            (external, utf16(text, bigEndian: false, mark: true), "external, little-endian, marked"),
            (plain, utf16(text, bigEndian: false, mark: false), "plain, native order, no mark"),
            (plain, utf16(text, bigEndian: false, mark: true), "plain, little-endian, marked"),
            (plain, utf16(text, bigEndian: true, mark: true), "plain, big-endian, marked"),
        ]
    }

    @Test func dataIsDecodedByTheTypeItDeclares() {
        // Two NUL-padded Latin letters are valid UTF-8 too: read as such, they would not be the text.
        for text in ["AB", "Copy \u{e9} \u{20ac} \u{1F600}"] {
            for found in utf16Cases(text) {
                let body = SystemPasteboard.body(
                    types: [found.type], value: { _ in found.data }, html: { nil })
                #expect(body == ClipboardFrame.Body(plain: text), "\(found.why): \(text)")
            }
        }
        let utf8 = Data("Copy \u{e9} \u{20ac}".utf8)
        let body = SystemPasteboard.body(
            types: [UTType.utf8PlainText.identifier], value: { _ in utf8 }, html: { nil })
        #expect(body == ClipboardFrame.Body(plain: "Copy \u{e9} \u{20ac}"))
        // A string is the text however its type is named.
        let string = SystemPasteboard.body(
            types: [UTType.utf16ExternalPlainText.identifier], value: { _ in "as is" }, html: { nil })
        #expect(string == ClipboardFrame.Body(plain: "as is"))
        // Bytes that are not text of the type they declare are no text.
        let broken = SystemPasteboard.body(
            types: [UTType.utf16ExternalPlainText.identifier], value: { _ in Data([0x00]) }, html: { nil })
        #expect(broken == nil)
    }

    @Test func utf16TextOfItemZeroIsReadWhateverItsByteOrder() throws {
        let pasteboard = try privatePasteboard()
        defer { UIPasteboard.remove(withName: pasteboard.name) }
        let device = SystemPasteboard(pasteboard)
        let text = "Copy \u{e9} \u{20ac} \u{1F600}"
        for found in utf16Cases(text) {
            pasteboard.setItems(
                [[found.type: found.data], [UTType.utf8PlainText.identifier: "the second item"]], options: [:])
            #expect(device.readText() == ClipboardFrame.Body(plain: text), "\(found.why)")
        }
    }

    @Test func theMarkupOfACopyWithNoTextIsNotFetched() {
        var fetched = 0
        let html = { () -> Data? in
            fetched += 1
            return Data("<img src=x>".utf8)
        }
        let types = [UTType.utf8PlainText.identifier, UTType.html.identifier]
        let empty = SystemPasteboard.body(types: types, value: { _ in "" }, html: html)
        #expect(empty == ClipboardFrame.Body(plain: ""))
        #expect(fetched == 0, "the markup of an empty copy was fetched")
        let full = SystemPasteboard.body(types: types, value: { _ in "text" }, html: html)
        #expect(full == ClipboardFrame.Body(plain: "text", html: "<img src=x>"))
        #expect(fetched == 1)
    }

    // MARK: The Paste control's load

    private func provider(text: String? = nil, html: String? = nil) -> NSItemProvider {
        let provider = NSItemProvider()
        if let text { provider.registerObject(text as NSString, visibility: .all) }
        if let html {
            provider.registerDataRepresentation(forTypeIdentifier: UTType.html.identifier, visibility: .all) { done in
                done(Data(html.utf8), nil)
                return nil
            }
        }
        return provider
    }

    private func load(_ providers: [NSItemProvider]) async -> ClipboardFrame.Body?? {
        let load = ClipboardPasteLoad()
        var result: ClipboardFrame.Body??
        load.start(providers: providers) { result = .some($0) }
        for _ in 0..<200 where result == nil { try? await Task.sleep(for: .milliseconds(10)) }
        return result
    }

    @Test func aProviderWithTextGivesTheText() async {
        let body = await load([provider(text: "plain text")])
        #expect(body == .some(ClipboardFrame.Body(plain: "plain text")))
    }

    @Test func aProviderWithTextAndHtmlGivesBoth() async {
        let body = await load([provider(text: "plain text", html: "<p>plain text</p>")])
        #expect(body == .some(ClipboardFrame.Body(plain: "plain text", html: "<p>plain text</p>")))
    }

    /// One item is pasted, the first with text: the card is offered when any item has text, so an item before it
    /// that has none must not end the tap in a failure.
    @Test func theFirstProviderWithTextIsReadAndNoOther() async {
        #expect(
            await load([provider(text: "first"), provider(text: "second")])
                == .some(ClipboardFrame.Body(plain: "first")))
        #expect(
            await load([provider(), provider(text: "second"), provider(text: "third")])
                == .some(ClipboardFrame.Body(plain: "second")))
        #expect(
            await load([provider(html: "<p>only markup</p>"), provider(text: "second")])
                == .some(ClipboardFrame.Body(plain: "second")), "the markup of another item is not the text's")
    }

    @Test func markupOfAnItemWithNoTextIsDropped() async {
        #expect(await load([provider(text: "", html: "<img src=x>")]) == .some(ClipboardFrame.Body(plain: "")))
    }

    @Test func markupOfAnEmptyCopyOnThePasteboardIsNotRead() throws {
        let pasteboard = try privatePasteboard()
        defer { UIPasteboard.remove(withName: pasteboard.name) }
        pasteboard.setItems(
            [[UTType.utf8PlainText.identifier: "", UTType.html.identifier: "<img src=x>"]], options: [:])
        let read = SystemPasteboard(pasteboard).readText()
        #expect(read?.html == nil, "the markup of an empty copy was read")
    }

    @Test func theTextOfALoadBelongsToTheLoadAndEndsWithIt() async throws {
        let slow = NSItemProvider()
        slow.registerObject("held" as NSString, visibility: .all)
        slow.registerDataRepresentation(forTypeIdentifier: UTType.html.identifier, visibility: .all) { done in
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.4) { done(Data("<p>held</p>".utf8), nil) }
            return nil
        }
        let cancelled = ClipboardPasteLoad()
        cancelled.start(providers: [slow]) { _ in }
        for _ in 0..<100 where cancelled.heldText == nil { try await Task.sleep(for: .milliseconds(10)) }
        #expect(cancelled.heldText == "held", "the text waits in the load while its markup loads")
        cancelled.cancel()
        #expect(cancelled.heldText == nil, "a cancelled load kept the text")

        let finished = ClipboardPasteLoad()
        var answer: ClipboardFrame.Body??
        finished.start(providers: [slow]) { answer = .some($0) }
        for _ in 0..<300 where answer == nil { try await Task.sleep(for: .milliseconds(10)) }
        #expect(answer == .some(ClipboardFrame.Body(plain: "held", html: "<p>held</p>")))
        #expect(finished.heldText == nil, "a finished load kept the text")
    }

    @Test func aControlThatReportsNoSizeStillGetsOneToTouch() {
        let target = ClipboardPasteTarget(paste: SizeProbePaste(), controlSize: { .zero })
        #expect(target.intrinsicContentSize == ClipboardPasteTarget.fallbackSize)
        let half = ClipboardPasteTarget(paste: SizeProbePaste(), controlSize: { CGSize(width: 120, height: 0) })
        #expect(half.intrinsicContentSize == ClipboardPasteTarget.fallbackSize)
    }

    @Test func aChangedControlSizeAsksTheLayoutAgain() {
        var size = CGSize.zero
        let target = ClipboardPasteTarget(paste: SizeProbePaste(), controlSize: { size })
        #expect(target.remeasure(), "the first size is new")
        #expect(!target.remeasure(), "the same size asks nothing")
        size = CGSize(width: 130, height: 48)
        #expect(target.remeasure())
        #expect(target.intrinsicContentSize == size)
        #expect(!target.remeasure())
    }

    /// The system reports the control's size a moment after it is in a window, and lays nothing out when it does:
    /// the target asks again until it has it, so the row gets the control's own size and not the fallback, and the
    /// control is hidden (so never tappable at another place) until it is laid out at that size.
    @Test(.timeLimit(.minutes(1))) func theRowTakesTheSizeReportedAfterTheControlIsInAWindow() async throws {
        var size = CGSize.zero
        var ended = 0
        let target = ClipboardPasteTarget(
            paste: SizeProbePaste(), controlSize: { size }, unavailable: { ended += 1 })
        let control = try #require(target.subviews.compactMap { $0 as? UIPasteControl }.first)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let root = UIViewController()
        lease.window.rootViewController = root
        root.view.addSubview(target)
        #expect(target.measured == ClipboardPasteTarget.fallbackSize)
        #expect(control.isHidden)
        try await Task.sleep(for: .milliseconds(120))
        size = CGSize(width: 87, height: 34)
        for _ in 0..<200 where target.measured != size { try await Task.sleep(for: .milliseconds(10)) }
        #expect(target.measured == size)
        #expect(control.isHidden, "not yet laid out at the size")
        target.frame = CGRect(origin: .zero, size: size)
        for _ in 0..<200 where control.isHidden { try await Task.sleep(for: .milliseconds(10)) }
        #expect(!control.isHidden)
        #expect(ended == 0)
    }

    /// iOS draws a control it reports no size for blank and dead: it is not shown, and the offer is told once.
    @Test(.timeLimit(.minutes(1))) func aControlWithNoSizeStaysHiddenAndIsToldAsUnavailable() async throws {
        var ended = 0
        let target = ClipboardPasteTarget(
            paste: SizeProbePaste(), controlSize: { .zero }, unavailable: { ended += 1 })
        let control = try #require(target.subviews.compactMap { $0 as? UIPasteControl }.first)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let root = UIViewController()
        lease.window.rootViewController = root
        root.view.addSubview(target)
        for _ in 0..<600 where ended == 0 { try await Task.sleep(for: .milliseconds(10)) }
        try await Task.sleep(for: .milliseconds(200))
        #expect(ended == 1)
        #expect(control.isHidden)
    }

    /// A size the system reports but the layout never takes still leaves the control shown where it is.
    @Test(.timeLimit(.minutes(1))) func aControlNeverLaidOutAtItsSizeIsShownAfterTheLastCheck() async throws {
        var ended = 0
        let target = ClipboardPasteTarget(
            paste: SizeProbePaste(), controlSize: { CGSize(width: 87, height: 34) }, unavailable: { ended += 1 })
        let control = try #require(target.subviews.compactMap { $0 as? UIPasteControl }.first)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let root = UIViewController()
        lease.window.rootViewController = root
        root.view.addSubview(target)
        #expect(control.isHidden)
        for _ in 0..<600 where control.isHidden { try await Task.sleep(for: .milliseconds(10)) }
        #expect(!control.isHidden)
        #expect(ended == 0)
    }

    @Test func providersWithNoTextGiveNothingToPaste() async {
        #expect(await load([]) == .some(nil))
        #expect(await load([provider()]) == .some(nil))
        #expect(await load([provider(html: "<p>only markup</p>")]) == .some(nil))
    }

    @Test func aCancelledLoadNeverAnswers() async {
        let load = ClipboardPasteLoad()
        var answers = 0
        load.start(providers: [provider(text: "late")]) { _ in answers += 1 }
        load.cancel()
        try? await Task.sleep(for: .milliseconds(300))
        #expect(answers == 0)
    }

    @Test func aTapGoesToTheBridgeWithItsTapNumberAndItsText() async throws {
        let rig = SyncRig()
        rig.bringUp()
        let target = ClipboardPasteTarget(paste: rig.sync)
        target.tapped([provider(text: "from the control")])
        for _ in 0..<200 where rig.guest.appliedSets.isEmpty {
            try await Task.sleep(for: .milliseconds(10))
            rig.pump()
        }
        #expect(rig.guest.appliedSets == [ClipboardFrame.Body(plain: "from the control")])
        #expect(rig.confirmations == 1)
        #expect(rig.pasteboard.contentReads == 0)
    }

    /// The tap takes the card down, and the card's view goes with it before the text has been loaded: the paste
    /// belongs to the tap, not to the view.
    @Test func aTapStillSendsItsTextWhenTheViewIsGoneAtOnce() async throws {
        let rig = SyncRig()
        rig.bringUp()
        var target: ClipboardPasteTarget? = ClipboardPasteTarget(paste: rig.sync)
        target?.tapped([provider(text: "sent as the card went")])
        target = nil
        for _ in 0..<200 where rig.guest.appliedSets.isEmpty {
            try await Task.sleep(for: .milliseconds(10))
            rig.pump()
        }
        #expect(rig.guest.appliedSets == [ClipboardFrame.Body(plain: "sent as the card went")])
        #expect(rig.confirmations == 1)
    }

    @Test func aTapThatTheBridgeRefusesLoadsNothing() async throws {
        let rig = SyncRig()
        rig.boot()
        let target = ClipboardPasteTarget(paste: rig.sync)
        target.tapped([provider(text: "refused")])
        try await Task.sleep(for: .milliseconds(200))
        #expect(rig.failures == 1)
        #expect(rig.guest.appliedSets.isEmpty)
    }

    @Test func theControlAcceptsPlainTextAndIsOneOfTheViewsSubviews() {
        let rig = SyncRig()
        let target = ClipboardPasteTarget(paste: rig.sync)
        #expect(target.pasteConfiguration?.acceptableTypeIdentifiers == [UTType.plainText.identifier])
        #expect(target.subviews.contains { $0 is UIPasteControl })
    }
}

/// A bridge that is never asked: the target here is only measured.
@MainActor
private final class SizeProbePaste: ClipboardPasting {
    func pasteControlActivated() -> Int? { nil }
    func pasteControlLoading(cancel: @escaping () -> Void) {}
    func pasteControlLoaded(tapNo: Int, body: ClipboardFrame.Body?) {}
}
