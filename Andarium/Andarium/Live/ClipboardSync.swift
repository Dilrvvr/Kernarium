// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import UIKit
import UniformTypeIdentifiers
import os

/// The device's pasteboard as the clipboard host uses it. `changeCount`,
/// `numberOfItems` and `hasStrings` are metadata: they never read content and
/// never prompt. `readText` is the one read of content, and the host calls it
/// only inside `paste(_:)`. Each of them is a request to the system's pasteboard
/// service that ends when the service answers and has no other bound, so the
/// metadata can be read off the main thread, and the offer does.
@MainActor
protocol ClipboardPasteboard: AnyObject, Sendable {
    nonisolated var changeCount: Int { get }
    nonisolated var numberOfItems: Int { get }
    nonisolated var hasStrings: Bool { get }
    func readText() -> ClipboardFrame.Body?
    func write(_ body: ClipboardFrame.Body, options: ClipboardWriteOptions)
    func clear()
}

/// `UIPasteboard.general`, or the pasteboard a test gives it.
@MainActor
final class SystemPasteboard: ClipboardPasteboard {
    nonisolated private let pasteboard: UIPasteboard

    init(_ pasteboard: UIPasteboard = .general) { self.pasteboard = pasteboard }

    nonisolated var changeCount: Int { pasteboard.changeCount }
    nonisolated var numberOfItems: Int { pasteboard.numberOfItems }
    nonisolated var hasStrings: Bool { pasteboard.hasStrings }

    /// Item zero only, for the key gate's paste; the Paste control takes the first item that has text
    /// (`ClipboardPasteLoad`).
    func readText() -> ClipboardFrame.Body? {
        let zero = IndexSet(integer: 0)
        return Self.body(
            types: pasteboard.types(forItemSet: zero)?.first ?? [],
            value: { pasteboard.values(forPasteboardType: $0, inItemSet: zero)?.first },
            html: { pasteboard.data(forPasteboardType: UTType.html.identifier, inItemSet: zero)?.first })
    }

    /// The copy of one item from what it offers: its types in the item's order, the value of one of them and the
    /// item's markup. The markup is read only for a copy with text: an empty copy takes the host's rows for it.
    static func body(types: [String], value: (String) -> Any?, html: () -> Data?) -> ClipboardFrame.Body? {
        guard let textType = types.first(where: { UTType($0)?.conforms(to: .plainText) == true }),
            let plain = value(textType).flatMap({ text($0, declaredAs: textType) })
        else { return nil }
        guard !plain.isEmpty else { return ClipboardFrame.Body(plain: plain) }
        return ClipboardFrame.Body(plain: plain, html: html().flatMap { String(data: $0, encoding: .utf8) })
    }

    /// A string as it is; data in the encoding its type declares. The UTF-16 types honour a byte-order mark and
    /// otherwise take their own order: the external representation is big-endian, the plain type is the device's
    /// own. Any other text type is UTF-8.
    static func text(_ value: Any, declaredAs type: String) -> String? {
        if let text = value as? String { return text }
        guard let data = value as? Data else { return nil }
        switch type {
        case UTType.utf16ExternalPlainText.identifier: return utf16(data, littleEndianWithoutMark: false)
        case UTType.utf16PlainText.identifier: return utf16(data, littleEndianWithoutMark: 1.littleEndian == 1)
        default: return String(data: data, encoding: .utf8)
        }
    }

    private static func utf16(_ data: Data, littleEndianWithoutMark: Bool) -> String? {
        var littleEndian = littleEndianWithoutMark
        var units = data
        if data.starts(with: [0xFE, 0xFF]) {
            littleEndian = false
            units = Data(data.dropFirst(2))
        } else if data.starts(with: [0xFF, 0xFE]) {
            littleEndian = true
            units = Data(data.dropFirst(2))
        }
        // A stray byte is no text: Foundation would read the units before it and drop it.
        guard units.count.isMultiple(of: 2) else { return nil }
        return String(data: units, encoding: littleEndian ? .utf16LittleEndian : .utf16BigEndian)
    }

    /// One item, the plain text and the HTML if there is one, replacing what was there.
    func write(_ body: ClipboardFrame.Body, options: ClipboardWriteOptions) {
        var item: [String: Any] = [UTType.utf8PlainText.identifier: body.plain]
        if let html = body.html { item[UTType.html.identifier] = html }
        var keyed: [UIPasteboard.OptionsKey: Any] = [:]
        if options.localOnly { keyed[.localOnly] = true }
        if let milliseconds = options.expiresAfterMilliseconds {
            keyed[.expirationDate] = Date(timeIntervalSinceNow: Double(milliseconds) / 1000)
        }
        pasteboard.setItems([item], options: keyed)
    }

    func clear() { pasteboard.items = [] }
}

/// What a look at the pasteboard for the offer found: metadata only.
nonisolated struct PasteboardLook: Equatable, Sendable {
    /// Nobody copies anything within this time of asking for a run's first look, wherever the copy is made.
    static let promptness = Duration.seconds(1)
    /// How old the reading may be when a copy is offered by it. The main thread hears of it when it can, and another
    /// device's copy may have taken the place of this one by then.
    static let freshness = Duration.milliseconds(250)

    var count: Int
    /// Whether it holds text; false without asking for a count that is settled (`ClipboardHost.settledCounts`).
    var hasStrings: Bool
    /// The count came within `promptness` of being asked for.
    var prompt: Bool
    /// When the pasteboard was last asked.
    var read = ContinuousClock.now

    var isFresh: Bool { ContinuousClock.now - read < Self.freshness }

    /// Asks the pasteboard: this waits for as long as the system's pasteboard service does not answer. Nil when the
    /// look is no longer `wanted` at its turn, and when the pasteboard changed between the count and the kind.
    static func take(
        at pasteboard: any ClipboardPasteboard, settled: Set<Int>?, asked: ContinuousClock.Instant,
        wanted: () -> Bool
    ) -> PasteboardLook? {
        guard wanted() else { return nil }
        let count = pasteboard.changeCount
        let prompt = ContinuousClock.now - asked < promptness
        guard let settled, !settled.contains(count), pasteboard.hasStrings else {
            return PasteboardLook(count: count, hasStrings: false, prompt: prompt)
        }
        guard pasteboard.changeCount == count else { return nil }
        return PasteboardLook(count: count, hasStrings: true, prompt: prompt)
    }
}

/// The connection to the guest's clipboard service, which `ClipboardStream` is.
protocol ClipboardLink: AnyObject {
    func open()
    func close()
    func send(_ frame: ClipboardFrame)
    /// The guest is paused or running again.
    func setPaused(_ paused: Bool)
}

extension ClipboardStream: ClipboardLink {}

/// vsock 5562, with the same bound on one attempt as the other private services'.
nonisolated struct ClipboardConnector: GuestStreamOpener {
    func openStream() throws -> Int32 {
        let descriptor = kernarium_runtime_loader_connect_vsock(ClipboardProtocol.port, 250)
        guard descriptor >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: -descriptor) ?? .EIO) }
        return descriptor
    }
}

/// The clipboard bridge's host half in a run: the machine (`ClipboardHost`), its
/// connection, the device's pasteboard, the key gate in front of Android's keys
/// and the clock. Every event of the system reaches the machine through here,
/// one at a time on the main thread, and the machine's deadlines run from one
/// timer that exists only while one is due.
///
/// The outcomes (a paste that could not be made, a tap that was confirmed) and
/// the offer of the Paste control (a copy on this device is there to send, and
/// the offer is over) are slots: they do nothing until something is attached to
/// them. While the application is in front the pasteboard's change count is
/// looked at once a second, for the offer: the count and whether it holds text,
/// never the text. A look runs off the main thread, one at a time: a pasteboard
/// service that does not answer holds back the offer and nothing else.
@MainActor
final class ClipboardSync: GuestKeyGate, ClipboardPasting {
    private static let logger = Logger(subsystem: Bundle.main.bundleIdentifier ?? "Andarium", category: "clipboard")

    /// Called for a paste that could not be made (K8) and for a tap that was confirmed (C3).
    var pasteFailed: (@MainActor () -> Void)?
    var pasteConfirmed: (@MainActor () -> Void)?
    /// Called when a copy on this device is to be offered to the Paste control (O1), and when what was offered is
    /// over: the control was tapped, the application left the front, the guest cannot be asked or the link is gone.
    var pasteOffered: (@MainActor () -> Void)?
    var pasteOfferEnded: (@MainActor () -> Void)?
    /// Whether the person can be shown an offer now. It is asked before a copy is marked as offered, so a copy that
    /// came while it said no is offered when it says yes.
    var canOffer: (@MainActor () -> Bool)?

    /// How often the pasteboard's change count is looked at while the application is in front. Another application's
    /// copy raises no notification.
    static let offerPollMilliseconds = 1_000

    private(set) var host: ClipboardHost!
    private let bridge: Bridge
    private var timer: DispatchSourceTimer?
    private var timerDue: Int64?
    private var offerPoll: DispatchSourceTimer?
    private var cancelLoad: (() -> Void)?
    private var guestPaused = false
    private var offerUp = false
    private var stopped = false
    private let looks: LookRunner
    /// The look that has not ended, and whether it still counts (`voidLook`).
    private var pendingLook: OSAllocatedUnfairLock<Bool>?
    private var pasteboardChanges: (any NSObjectProtocol)?

    /// Runs a look where it may wait, and says on the main thread what it found.
    typealias LookRunner =
        @MainActor (
            _ look: @escaping @Sendable () -> PasteboardLook?, _ found: @escaping @MainActor (PasteboardLook?) -> Void
        ) -> Void

    nonisolated private static let lookQueue = DispatchQueue(label: "andarium.pasteboard", qos: .userInitiated)
    nonisolated static let offMainThread: LookRunner = { look, found in
        lookQueue.async {
            let result = look()
            DispatchQueue.main.async { MainActor.assumeIsolated { found(result) } }
        }
    }

    /// `deliver` hands a key to Android (it must not come back through the gate).
    /// `makeLink` builds the connection, which reports its events to the handler it is given.
    init(
        capability: Bool, receivesAndroidCopies: Bool, pasteboard: (any ClipboardPasteboard)? = nil,
        looks: @escaping LookRunner = ClipboardSync.offMainThread,
        deliver: @escaping (UInt32, Bool) -> Void,
        clock: @escaping () -> Int64 = { Int64(DispatchTime.now().uptimeNanoseconds / 1_000_000) },
        continuousClock: @escaping () -> Int64 = {
            Int64(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1_000_000)
        },
        makeLink: (@escaping @Sendable (ClipboardStream.Event) -> Void) -> any ClipboardLink = {
            ClipboardStream(opener: ClipboardConnector(), events: $0)
        }
    ) {
        self.looks = looks
        bridge = Bridge(
            pasteboard: pasteboard ?? SystemPasteboard(), deliver: deliver, clock: clock,
            continuousClock: continuousClock)
        host = ClipboardHost(capability: capability, receivesAndroidCopies: receivesAndroidCopies, environment: bridge)
        bridge.sync = self
        bridge.link = makeLink { [weak self] event in
            DispatchQueue.main.async { MainActor.assumeIsolated { self?.linkEvent(event) } }
        }
        // iOS tells of this application's own copies (Settings has some) and of none made elsewhere.
        pasteboardChanges = NotificationCenter.default.addObserver(
            forName: UIPasteboard.changedNotification, object: nil, queue: nil
        ) { [weak self] _ in
            guard Thread.isMainThread else { return }
            MainActor.assumeIsolated { self?.voidLook() }
        }
    }

    // MARK: The run

    /// H0a, and the look that finds the copy a run began with.
    func guestWillStart() {
        run { host.guestWillStart() }
        if host.settledCounts == nil { look() }
    }
    /// H1.
    func guestDidBoot() { run { host.guestDidBoot() } }
    /// H5: the run ends, or the guest restarts. Nothing arrives after it.
    func guestDidStop() {
        run { host.guestDidStop() }
        endOffer()
    }
    func setGuestPaused(_ paused: Bool) {
        guestPaused = paused
        bridge.link?.setPaused(paused)
        run { host.setGuestPaused(paused) }
        if paused { endOffer() }
    }

    /// The bridge's deadlines and retry run only while the guest can be asked, and `pause` says when that changes,
    /// whatever changed it (an edge, the end of the media's grace, a remote Play, a resume finishing). This is the
    /// one place that follows the value: the first reading is taken now.
    func follow(_ pause: PauseController) {
        pause.onGuestCanBeAskedChanged = { [weak self] canBeAsked in self?.setGuestPaused(!canBeAsked) }
        setGuestPaused(!pause.guestCanBeAsked)
    }
    func willResignActive() {
        voidLook()
        stopOfferPoll()
        endOffer()
        run { host.willResignActive() }
    }

    func didBecomeActive() {
        run { host.didBecomeActive() }
        startOfferPoll()
        checkOffer()
    }

    /// The run is over for good: the connection and the timers go.
    func stop() {
        stopped = true
        voidLook()
        timer?.cancel()
        timer = nil
        stopOfferPoll()
        if let pasteboardChanges { NotificationCenter.default.removeObserver(pasteboardChanges) }
        bridge.link?.close()
    }

    /// One event of the connection.
    func linkEvent(_ event: ClipboardStream.Event) {
        guard !stopped else { return }
        switch event {
        case .opened: run { host.linkOpened() }
        case .attemptFailed: run { host.linkAttemptFailed() }
        case .lost:
            run { host.linkLost() }
            endOffer()
        case .malformed:
            run { host.protocolError() }
            endOffer()
        case .frame(let frame):
            run { host.received(frame) }
            // The frame that makes Android eligible is the moment the link is usable: a copy that waited for it.
            checkOffer()
        }
    }

    // MARK: The offer

    private func startOfferPoll() {
        guard offerPoll == nil, !stopped else { return }
        let poll = DispatchSource.makeTimerSource(queue: .main)
        let interval = DispatchTimeInterval.milliseconds(Self.offerPollMilliseconds)
        poll.schedule(deadline: .now() + interval, repeating: interval)
        poll.setEventHandler { [weak self, weak poll] in
            MainActor.assumeIsolated {
                guard let self else {
                    poll?.cancel()
                    return
                }
                self.checkOffer()
            }
        }
        offerPoll = poll
        poll.resume()
    }

    private func stopOfferPoll() {
        offerPoll?.cancel()
        offerPoll = nil
    }

    /// Looks whether a copy on this device is to be offered now, and says so when it is; ends the offer when the
    /// control can no longer start a tap. The poll, the application's activation and the link's frames call it.
    func checkOffer() {
        guard !stopped else { return }
        guard host.controlAvailable else {
            endOffer()
            return
        }
        guard mayOffer else { return }
        look()
    }

    private var mayOffer: Bool { !guestPaused && canOffer?() != false }

    /// One look at a time: the poll comes back to a pasteboard whose last look has not ended.
    private func look() {
        guard pendingLook == nil, !stopped else { return }
        let counts = OSAllocatedUnfairLock(initialState: true)
        pendingLook = counts
        let pasteboard = bridge.pasteboard
        let settled = host.settledCounts
        let asked = ContinuousClock.now
        looks({
            PasteboardLook.take(at: pasteboard, settled: settled, asked: asked, wanted: { counts.withLock(\.self) })
        }) { [weak self] in self?.found($0) }
    }

    /// What the look in progress finds says nothing any more: the application left the front, where the next copy is
    /// made, the pasteboard was seen to change, or the run is over.
    private func voidLook() { pendingLook?.withLock { $0 = false } }

    /// A look ended. It took its time, so what allowed the offer is asked again. A first look that is void or came
    /// late gives the run no baseline: the copy it found may be the run's own. An answer that is void, or that waited
    /// too long to be told, is thrown away and the pasteboard looked at again: it may speak of a copy that is gone,
    /// which would be offered now and the one in its place after it.
    private func found(_ result: PasteboardLook?) {
        let look = pendingLook?.withLock(\.self) == true ? result : nil
        pendingLook = nil
        guard !stopped else { return }
        run { host.lookedAtPasteboard(count: look?.prompt == true ? look?.count : nil) }
        guard let look, !look.hasStrings || look.isFresh else {
            checkOffer()
            return
        }
        guard mayOffer, run({ host.pasteOfferDue(count: look.count, hasStrings: look.hasStrings) }) else { return }
        offerUp = true
        pasteOffered?()
    }

    /// What was offered is over: said once, until the next offer.
    private func endOffer() {
        guard offerUp else { return }
        offerUp = false
        pasteOfferEnded?()
    }

    // MARK: GuestKeyGate

    func gateKey(usage: UInt32, pressed: Bool) -> Bool {
        run { host.hardwareKey(usage: usage, pressed: pressed) }
    }

    func gateKeysReleased() { run { host.hardwareKeysReleased() } }
    var gateClaimsPaste: Bool { host.claimsPaste }
    func gatePaste() { run { host.paste() } }
    func gateResponderChanged(_ isFirstResponder: Bool) { run { host.responderChanged(isFirstResponder) } }

    // MARK: ClipboardPasting

    /// A tap ends the offer, whether it can start a load or not: the card has done what it was for.
    func pasteControlActivated() -> Int? {
        endOffer()
        return run { host.pasteControlActivated() }
    }
    func pasteControlLoading(cancel: @escaping () -> Void) { cancelLoad = cancel }
    func pasteControlLoaded(tapNo: Int, body: ClipboardFrame.Body?) {
        run { host.pasteControlLoaded(tapNo: tapNo, body: body) }
    }

    // MARK: Time

    /// Runs one event of the machine, then sets the timer for the next
    /// deadline: the machine decides what is due, and this only wakes it.
    @discardableResult
    private func run<T>(_ event: () -> T) -> T {
        defer { rearm() }
        return event()
    }

    private func rearm() {
        guard !stopped else { return }
        guard let wake = host.nextWake else {
            timer?.cancel()
            timer = nil
            timerDue = nil
            return
        }
        guard wake != timerDue else { return }
        timer?.cancel()
        timerDue = wake
        let delay = max(0, wake - bridge.now)
        let next = DispatchSource.makeTimerSource(queue: .main)
        next.schedule(deadline: .now() + .milliseconds(Int(min(delay, Int64(Int32.max)))))
        next.setEventHandler { [weak self] in
            MainActor.assumeIsolated {
                guard let self else { return }
                self.timerDue = nil
                self.run { self.host.advance() }
            }
        }
        timer = next
        next.resume()
    }

    // MARK: What the machine uses

    /// The machine's environment: the clock, the connection, the pasteboard and Android's keys.
    @MainActor
    private final class Bridge: ClipboardHostEnvironment {
        weak var sync: ClipboardSync?
        var link: (any ClipboardLink)?
        let pasteboard: any ClipboardPasteboard
        private let deliver: (UInt32, Bool) -> Void
        private let clock: () -> Int64
        private let continuousClock: () -> Int64

        init(
            pasteboard: any ClipboardPasteboard, deliver: @escaping (UInt32, Bool) -> Void,
            clock: @escaping () -> Int64,
            continuousClock: @escaping () -> Int64
        ) {
            self.pasteboard = pasteboard
            self.deliver = deliver
            self.clock = clock
            self.continuousClock = continuousClock
        }

        var now: Int64 { clock() }
        var continuousNow: Int64 { continuousClock() }
        func openLink() { link?.open() }
        func closeLink() { link?.close() }
        func send(_ frame: ClipboardFrame) { link?.send(frame) }
        var pasteboardCount: Int { pasteboard.changeCount }
        var pasteboardHasItems: Bool { pasteboard.numberOfItems > 0 }
        var pasteboardHasStrings: Bool { pasteboard.hasStrings }
        func readPasteboardText() -> ClipboardFrame.Body? { pasteboard.readText() }
        func writePasteboard(_ body: ClipboardFrame.Body, options: ClipboardWriteOptions) {
            sync?.voidLook()
            pasteboard.write(body, options: options)
        }
        func clearPasteboard() { pasteboard.clear() }
        func deliverKey(usage: UInt32, pressed: Bool) { deliver(usage, pressed) }
        func pasteFailed() { sync?.pasteFailed?() }
        func pasteConfirmed() { sync?.pasteConfirmed?() }
        func cancelLoad() {
            sync?.cancelLoad?()
            sync?.cancelLoad = nil
        }
        /// Row ids, kinds and counts only: never the text.
        func trace(_ line: String) { ClipboardSync.logger.debug("\(line, privacy: .public)") }
    }
}

extension ClipboardSync {
    /// The run's clipboard offers the Paste control on the model's card: a copy on this device raises it (not while
    /// Settings covers it), and the end of the offer takes it down.
    func offer(on model: AppModel) {
        pasteOffered = { [weak model] in model?.offerClipboardPaste() }
        pasteOfferEnded = { [weak model] in model?.endClipboardOffer() }
        canOffer = { [weak model] in model?.session.reader.settingsOpen == 0 }
    }

    /// The offer's slots are cleared: the run is over.
    func stopOffering() {
        pasteOffered = nil
        pasteOfferEnded = nil
        canOffer = nil
    }
}
