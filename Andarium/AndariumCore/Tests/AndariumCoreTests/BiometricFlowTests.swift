// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// Where an inbox's drain waits, which a test runs by hand.
private final class Hand: @unchecked Sendable {
    private let lock = NSLock()
    private var blocks: [@Sendable () -> Void] = []
    private(set) var batches: [[BiometricStream.Event]] = []

    var waiting: Int { lock.withLock { blocks.count } }

    func schedule(_ block: @escaping @Sendable () -> Void) { lock.withLock { blocks.append(block) } }

    func deliver(_ batch: [BiometricStream.Event]) { lock.withLock { batches.append(batch) } }

    func runAll() {
        let due = lock.withLock { () -> [@Sendable () -> Void] in
            defer { blocks = [] }
            return blocks
        }
        for block in due { block() }
    }

    func inbox(capacity: Int = BiometricEventInbox.capacity) -> BiometricEventInbox {
        BiometricEventInbox(
            capacity: capacity, schedule: { [self] in schedule($0) }, deliver: { [self] in deliver($0) })
    }
}

private func cancel(_ number: UInt64) -> BiometricStream.Event {
    .frame(BiometricFrame(kind: .cancel, nonce: BiometricFixture.nonce, number: number))
}

private func auth(_ number: UInt64) -> BiometricStream.Event {
    .frame(BiometricFrame(kind: .auth, nonce: BiometricFixture.nonce, number: number))
}

/// What the sensor can make the host do, and how much of it.
struct BiometricFlowTests {
    // MARK: The inbox

    @Test func aBurstIsOneBatchInTheOrderItCame() {
        let hand = Hand()
        let inbox = hand.inbox()
        let burst: [BiometricStream.Event] = [.opened, auth(1), cancel(1), auth(2), .lost]
        for event in burst { inbox.post(event) }
        #expect(hand.waiting == 1, "one hop to the main thread for the whole burst")
        hand.runAll()
        #expect(hand.batches == [burst])
    }

    @Test func eventsAfterADrainHaveTheirOwnHop() {
        let hand = Hand()
        let inbox = hand.inbox()
        inbox.post(.opened)
        hand.runAll()
        inbox.post(auth(1))
        inbox.post(cancel(1))
        #expect(hand.waiting == 1)
        hand.runAll()
        #expect(hand.batches == [[.opened], [auth(1), cancel(1)]])
    }

    @Test func aDrainWithNothingToDeliverDeliversNothing() {
        let hand = Hand()
        let inbox = hand.inbox()
        inbox.post(.opened)
        hand.runAll()
        hand.runAll()
        #expect(hand.batches.count == 1)
        #expect(hand.waiting == 0)
    }

    @Test func aRepeatedCancelIsOneEvent() {
        let hand = Hand()
        let inbox = hand.inbox()
        for _ in 0..<10_000 { inbox.post(cancel(7)) }
        hand.runAll()
        #expect(hand.batches == [[cancel(7)]])
    }

    @Test func onlyTheSameCancelRightAfterItself() {
        let hand = Hand()
        let inbox = hand.inbox()
        let events: [BiometricStream.Event] = [
            cancel(7), cancel(8), cancel(7), auth(9), cancel(7), auth(9), auth(9), .opened, .opened,
        ]
        for event in events { inbox.post(event) }
        hand.runAll()
        #expect(hand.batches == [events], "another number, another frame between, or no cancel: nothing is merged")
    }

    @Test func aRepeatedCancelAfterADrainIsNotMergedWithTheEarlierOne() {
        let hand = Hand()
        let inbox = hand.inbox()
        inbox.post(cancel(7))
        hand.runAll()
        inbox.post(cancel(7))
        hand.runAll()
        #expect(hand.batches == [[cancel(7)], [cancel(7)]], "the machine saw the first; this one is its own event")
    }

    @Test func moreEventsThanTheCapacityAreOneBrokenWire() {
        let hand = Hand()
        let inbox = hand.inbox(capacity: 8)
        for number in 1...8 { inbox.post(auth(UInt64(number))) }
        hand.runAll()
        #expect(hand.batches.last?.count == 8, "as many as the capacity are delivered whole")
        for number in 1...500 { inbox.post(auth(UInt64(number))) }
        hand.runAll()
        #expect(hand.batches.last == [.malformed(.shape)], "an overflow leaves one event, and it ends the link")
    }

    @Test func anOverflowedInboxTakesNoMoreUntilItIsDrained() {
        let hand = Hand()
        let inbox = hand.inbox(capacity: 4)
        for number in 1...6 { inbox.post(auth(UInt64(number))) }
        inbox.post(.lost)
        #expect(hand.waiting == 1)
        hand.runAll()
        #expect(hand.batches == [[.malformed(.shape)]])
        inbox.post(.opened)
        hand.runAll()
        #expect(hand.batches.last == [.opened], "after the drain the inbox takes events again")
    }

    @Test func eventsFromManyThreadsAreAllDeliveredEachThreadsInItsOrder() {
        let hand = Hand()
        let inbox = hand.inbox(capacity: 10_000)
        DispatchQueue.concurrentPerform(iterations: 4) { thread in
            for index in 0..<1_000 { inbox.post(auth(UInt64(thread * 1_000 + index + 1))) }
        }
        hand.runAll()
        let numbers = (hand.batches.first ?? []).compactMap { event -> UInt64? in
            if case .frame(let frame) = event { return frame.number }
            return nil
        }
        #expect(numbers.count == 4_000)
        for thread in 0..<4 {
            let own = numbers.filter { ($0 - 1) / 1_000 == UInt64(thread) }
            #expect(own == own.sorted(), "thread \(thread) keeps its order")
            #expect(own.count == 1_000)
        }
    }

    @Test func theDefaultHopIsToTheMainThread() async {
        let seen = Locked<(main: Bool, numbers: [UInt64])>((true, []))
        await withCheckedContinuation { (done: CheckedContinuation<Void, Never>) in
            let inbox = BiometricEventInbox { events in
                let finished = seen.withLock { seen -> Bool in
                    seen.main = seen.main && Thread.isMainThread
                    for case .frame(let frame) in events { seen.numbers.append(frame.number) }
                    return seen.numbers.count == 20
                }
                if finished { done.resume() }
            }
            DispatchQueue.global().async {
                for number in 1...20 { inbox.post(auth(UInt64(number))) }
            }
        }
        let result = seen.withLock { $0 }
        #expect(result.main, "every batch is delivered on the main thread")
        #expect(result.numbers == Array(1...20), "and in order")
    }

    // MARK: The trace's limit

    @Test func aWindowAdmitsItsLinesThenSaysOnceThatTheRestAreLeftOut() {
        var limit = BiometricTraceLimit(lines: 3, windowMilliseconds: 1_000)
        #expect((0..<3).map { _ in limit.admit(at: 100) } == [.line, .line, .line])
        #expect(limit.admit(at: 200) == .limited, "the first line over the limit says so")
        #expect((0..<50).allSatisfy { _ in limit.admit(at: 300) == .left })
        #expect(limit.admit(at: 1_099) == .left)
    }

    @Test func aNewWindowAdmitsLinesAgain() {
        var limit = BiometricTraceLimit(lines: 2, windowMilliseconds: 1_000)
        _ = (0..<5).map { _ in limit.admit(at: 0) }
        #expect(limit.admit(at: 1_000) == .line)
        #expect(limit.admit(at: 1_000) == .line)
        #expect(limit.admit(at: 1_000) == .limited)
    }

    @Test func aClockThatWentBackStartsANewWindow() {
        var limit = BiometricTraceLimit(lines: 1, windowMilliseconds: 1_000)
        #expect(limit.admit(at: 5_000) == .line)
        #expect(limit.admit(at: 5_001) == .limited)
        #expect(limit.admit(at: 10) == .line)
    }
}

/// A value two threads may reach.
private final class Locked<Value>: @unchecked Sendable {
    private let lock = NSLock()
    private var value: Value
    init(_ value: Value) { self.value = value }
    func withLock<T>(_ body: (inout Value) -> T) -> T { lock.withLock { body(&value) } }
}
