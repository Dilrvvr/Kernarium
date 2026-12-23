// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
import UIKit
@testable import Andarium

/// A pasteboard whose service can stop answering, for the count and for the kind: a read waits until it answers again,
/// and gets what is there then, as `UIPasteboard`'s do. It notes the reads, and those the main thread made.
nonisolated final class StallingPasteboard: ClipboardPasteboard, @unchecked Sendable {
    /// What a call asks for; `change` is a write or a clear.
    enum Read { case count, kind, content, change }

    private let state = NSCondition()
    private var stalled: Set<Read> = []
    private var count = 100
    private var waiting = 0
    private var made: [Read] = []
    private var mainReads = 0
    private var mainContentReads = 0
    private var contents = 0
    /// A read on the main thread is let go after this, so that a test that fails ends too.
    static let release: TimeInterval = 3

    private func read<T>(_ read: Read, _ value: (Int) -> T) -> T {
        state.withLock {
            made.append(read)
            if Thread.isMainThread {
                mainReads += 1
                if read == .content { mainContentReads += 1 }
            }
            waiting += 1
            let limit = Date(timeIntervalSinceNow: Thread.isMainThread ? Self.release : 60)
            while stalled.contains(read), state.wait(until: limit) {}
            waiting -= 1
            return value(count)
        }
    }

    var changeCount: Int { read(.count) { $0 } }
    var numberOfItems: Int { read(.kind) { _ in 1 } }
    var hasStrings: Bool { read(.kind) { _ in true } }
    func readFirstText() -> (hasText: Bool, body: ClipboardFrame.Body?) {
        read(.content) { _ in (true, ClipboardFrame.Body(plain: "held")) }
    }

    var reads: [Read] { state.withLock { made } }
    var readsOnMain: Int { state.withLock { mainReads } }
    var contentReadsOnMain: Int { state.withLock { mainContentReads } }
    var readsWaiting: Int { state.withLock { waiting } }
    /// Reads of the text, and writes.
    var contentUses: Int { state.withLock { contents } }
    func copy() { state.withLock { count += 1 } }
    func stall(_ reads: Set<Read>) {
        state.withLock {
            stalled = reads
            state.broadcast()
        }
    }

    func readText() -> ClipboardFrame.Body? {
        read(.content) { _ in contents += 1 }
        return nil
    }
    func write(_ body: ClipboardFrame.Body, options: ClipboardWriteOptions) {
        read(.change) { _ in contents += 1 }
    }
    func clear() { read(.change) { _ in contents += 1 } }
    func ownWriteOptions(at count: Int) -> ClipboardWriteOptions { .none }
}

/// Looks that a test takes and tells of when it wants to.
@MainActor
private final class HeldLooks {
    private var look: (@Sendable () -> PasteboardLook?)?
    private var found: (@MainActor (PasteboardLook?) -> Void)?

    func run(
        _ look: @escaping @Sendable () -> PasteboardLook?, _ found: @escaping @MainActor (PasteboardLook?) -> Void
    ) {
        self.look = look
        self.found = found
    }

    /// The worker's part now, and what tells the main thread of it.
    func take() -> () -> Void {
        let result = look?()
        let found = found
        look = nil
        return { found?(result) }
    }
}

/// The device's pasteboard is another process's, and a read of it waits until that process answers. The main thread
/// makes none in a run that writes nothing to it, so a service that is stuck holds back the offer and nothing else.
@MainActor
@Suite(.serialized)
struct ClipboardLookTests {
    private func rig(_ pasteboard: StallingPasteboard) -> SyncRig {
        SyncRig(
            receivesAndroidCopies: false, pasteboard: pasteboard, looks: ClipboardSync.offMainThread,
            worker: ClipboardSync.workOffMainThread)
    }

    /// Polls until there is an offer, and a few times more: how many offers there are then.
    private func offersOfPolls(_ rig: SyncRig) async throws -> Int {
        _ = try await until {
            rig.sync.checkOffer()
            return rig.offers > 0
        }
        for _ in 0..<4 {
            rig.sync.checkOffer()
            try await Task.sleep(for: .milliseconds(50))
        }
        return rig.offers
    }

    private func leave(_ rig: SyncRig, copying pasteboard: StallingPasteboard) {
        rig.sync.willResignActive()
        pasteboard.copy()
        rig.sync.didBecomeActive()
        rig.pump()
    }

    /// Lets the main queue run until `done`, five seconds at most.
    private func until(_ done: () -> Bool) async throws -> Bool {
        let end = ContinuousClock.now + .seconds(5)
        while !done(), ContinuousClock.now < end { try await Task.sleep(for: .milliseconds(10)) }
        return done()
    }

    @Test func aPasteboardThatDoesNotAnswerHoldsBackTheOfferAndNothingElse() async throws {
        let pasteboard = StallingPasteboard()
        let rig = rig(pasteboard)
        rig.bringUp()
        #expect(try await until { rig.sync.host.settledCounts != nil }, "the run's first look ended")

        pasteboard.copy()
        pasteboard.stall([.count, .kind])
        let began = ContinuousClock.now
        rig.sync.checkOffer()
        rig.sync.willResignActive()
        rig.sync.didBecomeActive()
        rig.pump()
        rig.sync.linkEvent(.lost)
        rig.connect()
        for _ in 0..<5 { rig.sync.checkOffer() }
        #expect(ContinuousClock.now - began < .seconds(1), "the main thread waited for the pasteboard")
        #expect(try await until { pasteboard.readsWaiting == 1 }, "one look waits, and the poll adds no other")
        #expect(rig.offers == 0)

        pasteboard.stall([])
        #expect(try await until { rig.offers == 1 }, "the copy is offered when the service answers")
        #expect(pasteboard.readsOnMain == 0)
        rig.sync.stop()
    }

    @Test func aRunMakesNoReadOfThePasteboardOnTheMainThread() async throws {
        let pasteboard = StallingPasteboard()
        let rig = rig(pasteboard)
        rig.bringUp()
        #expect(try await until { rig.sync.host.settledCounts != nil })
        pasteboard.copy()
        rig.sync.checkOffer()
        #expect(try await until { rig.offers == 1 })
        rig.sync.willResignActive()
        pasteboard.copy()
        rig.sync.didBecomeActive()
        rig.pump()
        #expect(try await until { rig.offers == 2 }, "the poll offers the copy made while away")
        rig.sync.guestDidStop()
        rig.sync.guestWillStart()
        rig.sync.guestDidBoot()
        rig.connect()
        rig.sync.stop()
        #expect(pasteboard.readsOnMain == 0)
    }

    @Test func whatALookFindsAfterTheOfferMayNoLongerBeMadeIsKeptForLater() async throws {
        let pasteboard = StallingPasteboard()
        let rig = rig(pasteboard)
        rig.bringUp()
        #expect(try await until { rig.sync.host.settledCounts != nil })
        pasteboard.copy()
        pasteboard.stall([.count, .kind])
        rig.sync.checkOffer()
        rig.canOffer = false
        pasteboard.stall([])
        try await Task.sleep(for: .milliseconds(200))
        #expect(rig.offers == 0, "Settings opened while the look ran")
        rig.canOffer = true
        rig.sync.checkOffer()
        #expect(try await until { rig.offers == 1 }, "the copy was not marked as offered")
        rig.sync.stop()
    }

    /// A service that never answers: the run goes through its start, copies of both sides, a paste, a leave, the
    /// return and its end, and the main thread makes no call to the pasteboard. What is not written by the end of the
    /// run is never written.
    @Test func aPasteboardThatNeverAnswersHoldsBackItsOwnWorkAlone() async throws {
        let pasteboard = StallingPasteboard()
        pasteboard.stall([.count, .kind, .content, .change])
        let rig = SyncRig(
            automatic: true, pasteboard: pasteboard, looks: ClipboardSync.offMainThread,
            reads: ClipboardSync.readOffMainThread, worker: ClipboardSync.workOffMainThread)
        let began = ContinuousClock.now
        rig.bringUp()
        #expect(try await until { pasteboard.readsWaiting == 1 })
        rig.guest.copy("from android")
        rig.pump()
        rig.wait(600)
        rig.cmdV()
        rig.wait(10_000)
        #expect(rig.failures == 1, "the paste is given up")
        rig.sync.willResignActive()
        rig.sync.didEnterBackground()
        rig.sync.didBecomeActive()
        rig.pump()
        rig.guest.copy("again")
        rig.pump()
        rig.wait(600)
        for _ in 0..<5 { rig.sync.checkOffer() }
        rig.sync.guestDidStop()
        rig.sync.stop()
        #expect(ContinuousClock.now - began < .seconds(3), "the main thread waited for the pasteboard")
        pasteboard.stall([])
        #expect(try await until { pasteboard.readsWaiting == 0 })
        try await Task.sleep(for: .milliseconds(200))
        #expect(pasteboard.readsOnMain == 0)
        // The key gate's read of the paste above, which this application does not install, is still made.
        #expect(!pasteboard.reads.contains(.change), "nothing was written after the run ended")
    }

    /// iOS holds a read until the person answers its question. The read waits off the main thread, and the looks
    /// and the bridge go on.
    @Test func aReadThatIosHoldsKeepsTheMainThreadFreeAndIsSentWhenItEnds() async throws {
        let pasteboard = StallingPasteboard()
        let rig = SyncRig(
            automatic: true, pasteboard: pasteboard, looks: ClipboardSync.offMainThread,
            reads: ClipboardSync.readOffMainThread, worker: ClipboardSync.workOffMainThread)
        rig.bringUp()
        #expect(try await until { rig.sync.host.settledCounts != nil })
        pasteboard.copy()
        pasteboard.stall([.content])
        let began = ContinuousClock.now
        rig.sync.checkOffer()
        #expect(try await until { pasteboard.readsWaiting == 1 }, "the read waits")
        rig.sync.willResignActive()
        rig.sync.didBecomeActive()
        rig.pump()
        rig.sync.linkEvent(.lost)
        rig.connect()
        for _ in 0..<5 { rig.sync.checkOffer() }
        #expect(ContinuousClock.now - began < .seconds(3), "the main thread waited for the read")
        #expect(rig.guest.appliedSets.isEmpty)
        pasteboard.stall([])
        #expect(
            try await until {
                rig.pump()
                return rig.guest.appliedSets == [ClipboardFrame.Body(plain: "held")]
            }, "the text read is sent once the read ends")
        #expect(pasteboard.readsOnMain == 0)
        rig.sync.stop()
    }

    // MARK: A slow service and a copy made meanwhile

    /// The count comes after a copy that the person left the application for. It is no baseline.
    @Test func aCopyMadeAwayWhileTheRunsFirstLookWaitsIsOfferedOnce() async throws {
        let pasteboard = StallingPasteboard()
        let rig = rig(pasteboard)
        pasteboard.stall([.count])
        rig.bringUp()
        #expect(try await until { pasteboard.readsWaiting == 1 })
        leave(rig, copying: pasteboard)
        pasteboard.stall([])
        #expect(try await until { rig.sync.host.settledCounts != nil })
        #expect(try await offersOfPolls(rig) == 1)
        #expect(rig.sync.host.settledCounts == [101])
        rig.sync.stop()
    }

    /// A copy made beside the application, or on another device, with no leave between.
    @Test func aFirstLookThatWaitsIsNoBaselineWithoutALeaveEither() async throws {
        let pasteboard = StallingPasteboard()
        let rig = rig(pasteboard)
        pasteboard.stall([.count])
        rig.bringUp()
        #expect(try await until { pasteboard.readsWaiting == 1 })
        pasteboard.copy()
        try await Task.sleep(for: PasteboardLook.promptness)
        pasteboard.stall([])
        #expect(try await until { rig.sync.host.settledCounts != nil })
        #expect(try await offersOfPolls(rig) == 1)
        rig.sync.stop()
    }

    /// The runs share the worker. A look that waits for its turn is not made once its run is over.
    @Test func theLooksOfRunsThatAreOverDoNotHoldBackTheNextRuns() async throws {
        let pasteboard = StallingPasteboard()
        pasteboard.stall([.count])
        for _ in 0..<4 {
            let ended = rig(pasteboard)
            ended.boot()
            #expect(try await until { pasteboard.readsWaiting == 1 })
            ended.sync.stop()
        }
        let rig = rig(pasteboard)
        rig.boot()
        pasteboard.stall([])
        #expect(try await until { rig.sync.host.settledCounts != nil })
        #expect(pasteboard.reads == [.count, .count], "the one that was under way, and the new run's")
        rig.sync.stop()
    }

    /// The kind comes after another copy took the place of the one that was counted: neither the card nor its record
    /// is of the copy that is gone.
    @Test(arguments: [true, false])
    func aCopyThatIsReplacedWhileItsLookWaitsIsNotOfferedAndTheNewOneIsOnce(away: Bool) async throws {
        let pasteboard = StallingPasteboard()
        let rig = rig(pasteboard)
        rig.bringUp()
        #expect(try await until { rig.sync.host.settledCounts != nil })
        pasteboard.copy()
        pasteboard.stall([.kind])
        rig.sync.checkOffer()
        #expect(try await until { pasteboard.readsWaiting == 1 })
        if away { leave(rig, copying: pasteboard) } else { pasteboard.copy() }
        pasteboard.stall([])
        #expect(try await until { pasteboard.readsWaiting == 0 })
        #expect(try await offersOfPolls(rig) == 1)
        #expect(rig.sync.host.settledCounts == [100, 102])
        rig.sync.stop()
    }

    /// The look is over and the main thread hears of it after a leave, a copy and the return.
    @Test func aLookFromBeforeALeaveSaysNothingAfterIt() {
        let pasteboard = StallingPasteboard()
        let looks = HeldLooks()
        let rig = SyncRig(receivesAndroidCopies: false, pasteboard: pasteboard, looks: looks.run)
        rig.bringUp()
        looks.take()()
        pasteboard.copy()
        rig.sync.checkOffer()
        let tell = looks.take()
        leave(rig, copying: pasteboard)
        tell()
        #expect(rig.offers == 0 && rig.sync.host.settledCounts == [100])
        rig.sync.checkOffer()
        looks.take()()
        #expect(rig.offers == 1 && rig.sync.host.settledCounts == [100, 102])
        rig.sync.stop()
    }

    /// Both readings of the look found one copy; the main thread is busy, and hears of it when another device's copy
    /// has taken its place.
    @Test func aCopyThatIsReplacedBeforeTheMainThreadHearsOfItIsNotAnnounced() async throws {
        let pasteboard = StallingPasteboard()
        let looks = HeldLooks()
        let rig = SyncRig(receivesAndroidCopies: false, pasteboard: pasteboard, looks: looks.run)
        rig.bringUp()
        looks.take()()
        pasteboard.copy()
        rig.sync.checkOffer()
        let tell = looks.take()
        pasteboard.copy()
        try await Task.sleep(for: PasteboardLook.freshness)
        tell()
        #expect(rig.offers == 0 && rig.sync.host.settledCounts == [100])
        // It looks again by itself, and tells in time.
        looks.take()()
        #expect(rig.offers == 1 && rig.sync.host.settledCounts == [100, 102])
        rig.sync.checkOffer()
        looks.take()()
        #expect(rig.offers == 1, "one copy, one announcement")
        rig.sync.stop()
    }

    /// The application copies something itself while the main thread has not heard of a look.
    @Test func aSeenChangeOfThePasteboardMakesTheWaitingAnswerVoid() {
        let pasteboard = StallingPasteboard()
        let looks = HeldLooks()
        let rig = SyncRig(receivesAndroidCopies: false, pasteboard: pasteboard, looks: looks.run)
        rig.bringUp()
        looks.take()()
        pasteboard.copy()
        rig.sync.checkOffer()
        let tell = looks.take()
        pasteboard.copy()
        NotificationCenter.default.post(name: UIPasteboard.changedNotification, object: nil)
        tell()
        #expect(rig.offers == 0 && rig.sync.host.settledCounts == [100])
        looks.take()()
        #expect(rig.offers == 1 && rig.sync.host.settledCounts == [100, 102])
        rig.sync.stop()
    }

    /// A run that writes Android's copies: one takes the place of the device's copy that was looked at.
    @Test func aLookFromBeforeTheBridgesOwnWriteSaysNothingAfterIt() {
        let looks = HeldLooks()
        let rig = SyncRig(looks: looks.run)
        rig.bringUp()
        looks.take()()
        rig.pasteboard.copyOnDevice("on the device")
        rig.sync.checkOffer()
        let tell = looks.take()
        rig.guest.copy("on android")
        rig.pump()
        rig.wait(600)
        // A write expects the count of the last look that was told, and no look has told of the device's copy.
        withKnownIssue("Android's copy is not written over a copy that no look has seen") {
            #expect(rig.pasteboard.writes.map(\.body.plain) == ["on android"])
        }
        tell()
        #expect(rig.offers == 0)
        rig.sync.stop()
    }

    /// From a run's start to the text on Android's clipboard: the reads are the looks', and a tap makes none.
    @Test func aWholeOfferReadsTheCountAndTheKindAndNeverTheText() throws {
        let pasteboard = StallingPasteboard()
        let looks = HeldLooks()
        let rig = SyncRig(receivesAndroidCopies: false, pasteboard: pasteboard, looks: looks.run)
        rig.bringUp()
        looks.take()()
        #expect(pasteboard.reads == [.count], "the first look")
        rig.sync.checkOffer()
        looks.take()()
        #expect(pasteboard.reads == [.count, .count], "nothing new: the count alone")
        pasteboard.copy()
        rig.sync.checkOffer()
        looks.take()()
        #expect(rig.offers == 1)
        #expect(pasteboard.reads == [.count, .count, .count, .kind, .count])
        #expect(pasteboard.contentUses == 0, "before the tap")
        let tap = try #require(rig.sync.pasteControlActivated())
        rig.sync.pasteControlLoaded(tapNo: tap, body: ClipboardFrame.Body(plain: "from the control's providers"))
        rig.pump()
        #expect(rig.confirmations == 1)
        #expect(pasteboard.reads.count == 5 && pasteboard.contentUses == 0, "the tap and after it")
        rig.sync.stop()
    }
}
