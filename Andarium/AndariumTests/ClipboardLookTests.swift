// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// A pasteboard whose service can stop answering: a read waits until it answers again, as `UIPasteboard`'s do.
/// It notes the reads the main thread made.
nonisolated private final class StallingPasteboard: ClipboardPasteboard, @unchecked Sendable {
    private let state = NSCondition()
    private var stalled = false
    private var count = 100
    private var waiting = 0
    private var mainReads = 0
    /// A read on the main thread is let go after this, so that a test that fails ends too.
    static let release: TimeInterval = 3

    private func read<T>(_ value: (Int) -> T) -> T {
        state.withLock {
            if Thread.isMainThread { mainReads += 1 }
            waiting += 1
            let limit = Date(timeIntervalSinceNow: Thread.isMainThread ? Self.release : 60)
            while stalled, state.wait(until: limit) {}
            waiting -= 1
            return value(count)
        }
    }

    var changeCount: Int { read { $0 } }
    var numberOfItems: Int { read { _ in 1 } }
    var hasStrings: Bool { read { _ in true } }

    var readsOnMain: Int { state.withLock { mainReads } }
    var readsWaiting: Int { state.withLock { waiting } }
    func copy() { state.withLock { count += 1 } }
    func stall(_ on: Bool) {
        state.withLock {
            stalled = on
            state.broadcast()
        }
    }

    @MainActor func readText() -> ClipboardFrame.Body? { nil }
    @MainActor func write(_ body: ClipboardFrame.Body, options: ClipboardWriteOptions) {}
    @MainActor func clear() {}
}

/// The device's pasteboard is another process's, and a read of it waits until that process answers. The main thread
/// makes none in a run that writes nothing to it, so a service that is stuck holds back the offer and nothing else.
@MainActor
@Suite(.serialized)
struct ClipboardLookTests {
    private func rig(_ pasteboard: StallingPasteboard) -> SyncRig {
        SyncRig(receivesAndroidCopies: false, pasteboard: pasteboard, looks: ClipboardSync.offMainThread)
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
        pasteboard.stall(true)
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

        pasteboard.stall(false)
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
        pasteboard.stall(true)
        rig.sync.checkOffer()
        rig.canOffer = false
        pasteboard.stall(false)
        try await Task.sleep(for: .milliseconds(200))
        #expect(rig.offers == 0, "Settings opened while the look ran")
        rig.canOffer = true
        rig.sync.checkOffer()
        #expect(try await until { rig.offers == 1 }, "the copy was not marked as offered")
        rig.sync.stop()
    }
}
