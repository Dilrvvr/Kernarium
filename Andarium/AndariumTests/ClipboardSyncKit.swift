// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
@testable import Andarium

/// The device's pasteboard as a test sees it: what was read, in which way, and what was written.
@MainActor
final class FakeDevicePasteboard: ClipboardPasteboard {
    struct Write: Equatable {
        var body: ClipboardFrame.Body
        var options: ClipboardWriteOptions
    }

    private(set) var count = 100
    private(set) var text: String?
    private(set) var html: String?
    /// Reads that tell nothing of the content: the count, whether there are items, whether they are strings.
    private(set) var metadataReads = 0
    /// Reads of the content itself.
    private(set) var contentReads = 0
    /// iOS gives nothing for a read, as it does where its setting is Deny.
    var withholds = false
    private(set) var writes: [Write] = []
    private(set) var clears = 0
    /// How long each content read of the first item takes on this clock, as a read iOS asks about does.
    var clock: SyncClock?
    var readTakes: Int64 = 0

    // The rig's looks run on the main thread (`SyncRig.inline`), so these are always read there.
    nonisolated var changeCount: Int {
        MainActor.assumeIsolated {
            metadataReads += 1
            return count
        }
    }

    /// An item without text is there, as a picture is.
    var picture = false

    nonisolated var numberOfItems: Int {
        MainActor.assumeIsolated {
            metadataReads += 1
            return text == nil && !picture ? 0 : 1
        }
    }

    /// The options of the application's write that left the count where it is.
    private var lastWrite: (count: Int, options: ClipboardWriteOptions)?

    nonisolated func ownWriteOptions(at count: Int) -> ClipboardWriteOptions {
        MainActor.assumeIsolated { lastWrite?.count == count ? lastWrite?.options ?? .none : .none }
    }

    nonisolated var hasStrings: Bool {
        MainActor.assumeIsolated {
            metadataReads += 1
            return text != nil
        }
    }

    nonisolated func readText() -> ClipboardFrame.Body? {
        MainActor.assumeIsolated {
            contentReads += 1
            return text.map { ClipboardFrame.Body(plain: $0, html: html) }
        }
    }

    /// What happens while iOS holds a content read of the first item.
    var duringRead: (@MainActor () -> Void)?

    nonisolated func readFirstText() -> (hasText: Bool, body: ClipboardFrame.Body?) {
        MainActor.assumeIsolated {
            contentReads += 1
            clock?.now += readTakes
            duringRead?()
            guard let text else { return (false, nil) }
            return (true, withholds ? nil : ClipboardFrame.Body(plain: text, html: html))
        }
    }

    nonisolated func write(_ body: ClipboardFrame.Body, options: ClipboardWriteOptions) {
        MainActor.assumeIsolated {
            writes.append(Write(body: body, options: options))
            text = body.plain
            html = body.html
            picture = false
            count += 1
            lastWrite = (count, options)
        }
    }

    nonisolated func clear() {
        MainActor.assumeIsolated {
            clears += 1
            text = nil
            html = nil
            picture = false
            count += 1
        }
    }

    /// The person copies on the device.
    func copyOnDevice(_ copied: String, html markup: String? = nil) {
        text = copied
        html = markup
        picture = false
        count += 1
    }
}

/// The connection to the guest's service, which a test drives.
@MainActor
final class FakeClipboardLink: ClipboardLink {
    private(set) var opens = 0
    private(set) var closes = 0
    private(set) var sent: [ClipboardFrame] = []
    private(set) var pauses: [Bool] = []

    func open() { opens += 1 }
    func close() { closes += 1 }
    func send(_ frame: ClipboardFrame) { sent.append(frame) }
    func setPaused(_ paused: Bool) { pauses.append(paused) }

    func take() -> [ClipboardFrame] {
        defer { sent.removeAll() }
        return sent
    }
}

/// A key as it reached Android.
struct DeliveredKey: Equatable {
    var usage: UInt32
    var pressed: Bool
}

/// The events of the connection, which the sync's link reports from the thread it likes.
final class SyncEventPort: @unchecked Sendable {
    private let lock = NSLock()
    private var handler: (@Sendable (ClipboardStream.Event) -> Void)?
    func set(_ new: @escaping @Sendable (ClipboardStream.Event) -> Void) { lock.withLock { handler = new } }
    func report(_ event: ClipboardStream.Event) { lock.withLock { handler }?(event) }
}

/// Automatic reads a test ends when it says: iOS's question is in between.
@MainActor
final class HeldReads {
    private struct Held {
        var read: @Sendable () -> ClipboardRead
        var done: @MainActor (ClipboardRead) -> Void
    }

    private var held: [Held] = []
    private(set) var started = 0

    var count: Int { held.count }

    var isEmpty: Bool { held.isEmpty }

    var runner: ClipboardSync.ReadRunner {
        { [self] read, done in
            started += 1
            held.append(Held(read: read, done: done))
        }
    }

    /// The oldest read ends, with what the pasteboard holds now.
    func finish() {
        guard !held.isEmpty else { return }
        let next = held.removeFirst()
        next.done(next.read())
    }
}

/// A virtual clock for the sync's machine.
@MainActor
final class SyncClock {
    var now: Int64 = 1_000_000
    /// Time the device slept: `now` does not count it, the continuous clock does.
    var slept: Int64 = 0
}

/// A `ClipboardSync` over a fake pasteboard and a fake connection, with the package's fake guest on the other end
/// of the codec and a clock the test moves. The sync's own timer runs on the clock's time.
@MainActor
final class SyncRig {
    let pasteboard = FakeDevicePasteboard()
    let link = FakeClipboardLink()
    let guest = FakeClipboardGuest()
    let port = SyncEventPort()
    let clock = SyncClock()
    var delivered: [DeliveredKey] = []
    private(set) var sync: ClipboardSync!
    /// A pasteboard in place of the fake one, and where its looks run.
    private let other: (any ClipboardPasteboard)?
    private let looks: ClipboardSync.LookRunner
    /// Where the automatic reads run: held by the rig unless the test gives another.
    private let readRunner: ClipboardSync.ReadRunner?
    let reads = HeldReads()
    /// Where the other calls to the pasteboard run: at once, unless the test gives another.
    private let worker: ClipboardSync.Worker?
    /// What those calls still have to tell the main thread: `pump` tells it.
    private var told: [@MainActor () -> Void] = []
    private(set) var codecFailures = 0
    private(set) var failures = 0
    private(set) var confirmations = 0
    /// The offers the sync raised and ended, and whether the person can be shown one.
    private(set) var offers = 0
    private(set) var offerEnds = 0
    var canOffer = true
    /// Whether this rig's syncs read new copies themselves, and what iOS showed of the reads.
    private(set) var automatic = false
    private(set) var stops: [Bool] = []
    private(set) var stopReasons: [ClipboardHost.ReadStop] = []
    private(set) var allowedReports = 0
    private(set) var askedReports = 0
    private(set) var refusedReports = 0
    /// Whether iOS has asked on this rig's device; a read it is asked about says so too.
    var iOSHasAsked = true

    /// Looks at the pasteboard at once, for a test that asks right after.
    nonisolated static let inline: ClipboardSync.LookRunner = { look, found in found(look()) }

    init(
        capability: Bool = true, receivesAndroidCopies: Bool = true, automatic: Bool = false,
        pasteboard: (any ClipboardPasteboard)? = nil,
        looks: @escaping ClipboardSync.LookRunner = SyncRig.inline,
        reads readRunner: ClipboardSync.ReadRunner? = nil, worker: ClipboardSync.Worker? = nil,
        forward: ((UInt32, Bool) -> Void)? = nil
    ) {
        other = pasteboard
        self.looks = looks
        self.readRunner = readRunner
        self.worker = worker
        self.pasteboard.clock = clock
        sync = makeSync(
            capability: capability, receivesAndroidCopies: receivesAndroidCopies, automatic: automatic,
            forward: forward)
    }

    /// A sync of this rig's parts: the run's own makes it when the runtime starts.
    func makeSync(
        capability: Bool = true, receivesAndroidCopies: Bool = true, automatic: Bool = false,
        forward: ((UInt32, Bool) -> Void)? = nil
    ) -> ClipboardSync {
        self.automatic = automatic
        let clock = clock
        let port = port
        let link = link
        let atOnce: ClipboardSync.Worker = { [weak self] work in
            let then = work()
            self?.told.append(then)
        }
        // The test's clock is read on the main thread only, where the rig's own reads end.
        var readClock = PasteboardRead.monotonic
        if readRunner == nil { readClock = { MainActor.assumeIsolated { clock.now } } }
        let made = ClipboardSync(
            capability: capability, receivesAndroidCopies: receivesAndroidCopies, automatic: automatic,
            pasteboard: other ?? pasteboard, looks: looks, reads: readRunner ?? reads.runner,
            worker: worker ?? atOnce, readClock: readClock,
            deliver: { [weak self] usage, pressed in
                self?.delivered.append(DeliveredKey(usage: usage, pressed: pressed))
                forward?(usage, pressed)
            },
            clock: { MainActor.assumeIsolated { clock.now } },
            continuousClock: { MainActor.assumeIsolated { clock.now + clock.slept } },
            makeLink: { handler in
                port.set(handler)
                return link
            })
        made.pasteFailed = { [weak self] in self?.failures += 1 }
        made.pasteConfirmed = { [weak self] in self?.confirmations += 1 }
        made.pasteOffered = { [weak self] in self?.offers += 1 }
        made.pasteOfferEnded = { [weak self] in self?.offerEnds += 1 }
        made.canOffer = { [weak self] in self?.canOffer ?? false }
        made.readsStopped = { [weak self] why, first in
            self?.stops.append(first)
            self?.stopReasons.append(why)
        }
        made.readAllowed = { [weak self] in self?.allowedReports += 1 }
        made.readAsked = { [weak self] refused in
            self?.askedReports += 1
            if refused { self?.refusedReports += 1 }
            self?.iOSHasAsked = true
        }
        made.iOSHasAsked = { [weak self] in self?.iOSHasAsked ?? false }
        return made
    }

    /// The sync of a run that the runtime makes through this rig: it replaces the rig's own.
    func adopt(receivesAndroidCopies: Bool, automatic: Bool, forward: ((UInt32, Bool) -> Void)?) -> ClipboardSync {
        sync = makeSync(receivesAndroidCopies: receivesAndroidCopies, automatic: automatic, forward: forward)
        return sync
    }

    /// Moves frames both ways until neither end has any.
    func pump() {
        for _ in 0..<200 {
            var moved = false
            while !told.isEmpty {
                moved = true
                told.removeFirst()()
            }
            for frame in link.take() {
                moved = true
                if let decoded = roundTrip(frame, .toGuest) { guest.receive(decoded) }
            }
            for frame in guest.drain() {
                moved = true
                if let decoded = roundTrip(frame, .toHost) { sync.linkEvent(.frame(decoded)) }
            }
            if !moved { break }
        }
    }

    private func roundTrip(_ frame: ClipboardFrame, _ direction: ClipboardProtocol.Direction) -> ClipboardFrame? {
        do {
            return try ClipboardProtocol.decode(try frame.encoded(), direction: direction)
        } catch {
            codecFailures += 1
            return nil
        }
    }

    /// H0a and H1.
    func boot() {
        sync.guestWillStart()
        sync.guestDidBoot()
    }

    /// The first backoff passes, the link opens and the handshake runs: a host that is Live, connected and eligible.
    func bringUp() {
        boot()
        sync.didBecomeActive()
        sync.gateResponderChanged(true)
        connect()
    }

    /// The backoff elapses, the connection is made and the handshake runs to quiescence.
    func connect() {
        if let wake = sync.host.nextWake, wake > clock.now { clock.now = wake }
        sync.host.advance()
        sync.linkEvent(.opened)
        guest.connect()
        pump()
    }

    /// Time passes: the deadlines that fall due run, in order.
    func wait(_ milliseconds: Int64) {
        let end = clock.now + milliseconds
        for _ in 0..<1000 {
            guard let wake = sync.host.nextWake, wake <= end else { break }
            if wake > clock.now { clock.now = wake }
            sync.host.advance()
            pump()
        }
        clock.now = max(clock.now, end)
        sync.host.advance()
        pump()
    }

    // MARK: The keys

    static let command: UInt32 = 0xE3
    static let control: UInt32 = 0xE0
    static let v: UInt32 = 0x19
    static let a: UInt32 = 0x04

    /// What a paste leaves on Android's keyboard.
    static let controlV = [
        DeliveredKey(usage: control, pressed: true), DeliveredKey(usage: v, pressed: true),
        DeliveredKey(usage: v, pressed: false), DeliveredKey(usage: control, pressed: false),
    ]

    /// Cmd-V as the display delivers it: Command, V (passed up), `paste(_:)`, then the releases.
    func cmdV() {
        _ = sync.gateKey(usage: Self.command, pressed: true)
        _ = sync.gateKey(usage: Self.v, pressed: true)
        sync.gatePaste()
        pump()
        _ = sync.gateKey(usage: Self.v, pressed: false)
        _ = sync.gateKey(usage: Self.command, pressed: false)
        pump()
    }
}
