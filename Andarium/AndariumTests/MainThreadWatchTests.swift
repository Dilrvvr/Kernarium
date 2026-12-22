// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import Testing
import UIKit

@testable import Andarium

/// The record of a main thread that stops answering (`AndariumMainThreadWatch`).
@Suite(.serialized) @MainActor struct MainThreadWatchTests {
    /// Steps `rule` at each second given, with the main thread's answer.
    private func steps(
        _ rule: inout AndariumMainThreadRule, _ seconds: [Double], answered: Bool, waiting: Bool = true
    ) -> [AndariumMainThreadStep] {
        seconds.map { now in
            var silent = 0.0
            return andarium_main_thread_rule_step(&rule, now, answered, waiting, &silent)
        }
    }

    private func answering() -> AndariumMainThreadRule {
        var rule = andarium_main_thread_rule()
        _ = steps(&rule, [0], answered: true)
        return rule
    }

    @Test func aStackIsTakenAtThreeTenAndThirtySeconds() {
        var rule = answering()
        let taken = steps(&rule, (1...40).map(Double.init), answered: false)
        #expect(taken.enumerated().filter { $0.element == .capture }.map { $0.offset + 1 } == [3, 10, 30])
        #expect(steps(&rule, [41, 42], answered: true) == [.ended, .ask])
    }

    @Test func aBusyMainThreadIsLeftUntilTenSeconds() {
        var rule = answering()
        let taken = steps(&rule, (1...12).map(Double.init), answered: false, waiting: false)
        #expect(taken.firstIndex(of: .capture) == 9)
    }

    @Test func aLaunchThatHasNotAnsweredYetIsNoFreeze() {
        var rule = andarium_main_thread_rule()
        #expect(steps(&rule, (0...40).map(Double.init), answered: false).allSatisfy { $0 == .none })
    }

    /// A suspended application, a debugger's stop and a host with no time to
    /// give all stop the watch as well as the main thread.
    @Test func timeTheWatchDidNotRunIsNotHeldAgainstTheMainThread() {
        var rule = answering()
        #expect(steps(&rule, [1, 2, 600, 601, 602], answered: false).allSatisfy { $0 == .none })
        #expect(steps(&rule, [603], answered: false) == [.capture])
        // The freeze stays open over a later pause, without the pause's time.
        #expect(steps(&rule, [900, 901, 902, 903, 904], answered: false).allSatisfy { $0 == .none })
        #expect(steps(&rule, [905, 906], answered: false).contains(.capture))
    }

    @Test func aSlowHostNeverCounts() {
        var rule = answering()
        #expect(
            steps(&rule, stride(from: 2, to: 120, by: 2).map(Double.init), answered: false).allSatisfy { $0 == .none })
    }

    /// The stack of frame records in memory, each with the address of the next one and its caller.
    private func walk(_ callers: [UInt64], link: UInt64) -> [UInt64] {
        let records = UnsafeMutablePointer<UInt64>.allocate(capacity: callers.count * 2)
        defer { records.deallocate() }
        for (index, caller) in callers.enumerated() {
            let next = index + 1 < callers.count ? UInt64(UInt(bitPattern: records + 2 * (index + 1))) : 0
            records[2 * index] = next
            records[2 * index + 1] = caller
        }
        // Room beyond the limit, for a walk that does not keep to it.
        var addresses = [UInt64](repeating: 0, count: Int(ANDARIUM_MAIN_THREAD_FRAMES) + 8)
        let count = andarium_main_thread_walk(1, link, UInt64(UInt(bitPattern: records)), &addresses)
        return Array(addresses.prefix(count))
    }

    @Test func theLinkRegistersCallerStandsOnceInAStackAndARepeatedCallerEachTime() {
        #expect(walk([7, 8], link: 7) == [1, 7, 8], "the function that waits made a frame: its caller is in both")
        #expect(walk([8, 9], link: 7) == [1, 7, 8, 9])
        #expect(walk([7, 7, 7, 9], link: 7) == [1, 7, 7, 7, 9], "a function that calls itself")
    }

    /// A stopped thread waits for the reads of its stack, so an endless one ends at the limit whatever it holds.
    @Test(arguments: [7, 8]) func anEndlessStackEndsAtTheLimit(caller: UInt64) {
        let stack = walk(Array(repeating: caller, count: 2048), link: 7)
        #expect(stack.count >= Int(ANDARIUM_MAIN_THREAD_FRAMES) - 1 && stack.count <= Int(ANDARIUM_MAIN_THREAD_FRAMES))
        #expect(stack.dropFirst(2).allSatisfy { $0 == caller })
    }

    private func file() -> URL {
        FileManager.default.temporaryDirectory.appendingPathComponent("main-thread-\(UUID().uuidString).txt")
    }

    private func quickRule() -> AndariumMainThreadRule {
        var rule = andarium_main_thread_rule()
        rule.tick = 0.1
        rule.stages = (0.3, 0.8, 1.2)
        return rule
    }

    /// The main thread waits here until the watch has written what it waits in.
    @inline(never) private func waitForReport(_ watch: AndariumMainThreadWatch, captures: UInt) {
        let written = DispatchSemaphore(value: 0)
        Thread.detachNewThread {
            let deadline = Date().addingTimeInterval(30)
            while watch.captures < captures, Date() < deadline { usleep(20_000) }
            written.signal()
        }
        written.wait()
    }

    private func watch(_ url: URL, limit: UInt = 256 * 1024) -> AndariumMainThreadWatch {
        AndariumMainThreadWatch(file: url, rule: quickRule(), limit: limit)
    }

    /// In front, and the main thread has answered.
    private func inFront(_ watch: AndariumMainThreadWatch) async throws {
        watch.resume()
        let checks = watch.checks
        for _ in 0..<500 where watch.checks < checks + 3 { try await Task.sleep(for: .milliseconds(20)) }
        #expect(watch.checks >= checks + 3)
    }

    private func lines(of url: URL) throws -> [String] {
        try String(contentsOf: url, encoding: .utf8).split(separator: "\n").map(String.init)
    }

    @Test func aBlockedMainThreadLeavesItsStack() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = watch(url)
        #expect(watch.start())
        defer { watch.stop() }
        try await inFront(watch)
        waitForReport(watch, captures: 3)
        #expect(watch.captures == 3)
        for _ in 0..<500 where watch.endedFreezes == 0 { try await Task.sleep(for: .milliseconds(20)) }
        #expect(watch.endedFreezes == 1)

        let lines = try lines(of: url)
        #expect(lines.filter { $0.hasPrefix("freeze ") }.count == 1)
        #expect(lines.filter { $0.hasPrefix("still ") }.count == 2)
        #expect(lines.contains { $0.hasPrefix("answered after ") })
        // The stack goes from the wait in the kernel down to this function.
        let main = try #require(lines.firstIndex { $0.hasPrefix("thread 0 main ") })
        #expect(!lines[main].hasSuffix(" moving"))
        // A thread is a number and a state: its name may say what it works on.
        #expect(
            lines.filter { $0.hasPrefix("thread ") }.allSatisfy {
                $0.wholeMatch(of: /thread \d+ (main )?state \d+( moving)?/) != nil
            })
        let stack = lines[(main + 1)...].prefix { $0.hasPrefix("  ") }
        #expect(stack.first?.contains("libsystem_kernel.dylib+0x") == true, "\(stack)")
        #expect(stack.count > 5)
        #expect(lines.contains { $0.hasPrefix("name ") && $0.contains("semaphore_wait_trap") }, "\(stack)")
        #expect(lines.contains { $0.hasPrefix("name ") && $0.contains("waitForReport") }, "\(stack)")
        // Every image of a stack has its load address and identifier.
        let images = Set(lines.filter { $0.hasPrefix("image ") }.map { $0.split(separator: " ")[1] })
        #expect(
            stack.allSatisfy { frame in
                images.contains { frame.contains(" \($0)+0x") }
            })
    }

    /// A thread that runs is not stopped, so its record says no more than where it stood.
    @Test func aBusyMainThreadLeavesThePlaceWhereItStood() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = watch(url)
        #expect(watch.start())
        defer { watch.stop() }
        try await inFront(watch)
        let end = ContinuousClock.now + .seconds(30)
        while watch.captures < 1, ContinuousClock.now < end {}
        #expect(watch.captures == 1)
        let lines = try lines(of: url)
        let main = try #require(lines.firstIndex { $0.hasPrefix("thread 0 main ") })
        #expect(lines[main].hasSuffix(" moving"))
        #expect((1...2).contains(lines[(main + 1)...].prefix { $0.hasPrefix("  ") }.count))
    }

    /// The start of the application, and all it does while it is not in front.
    @Test func aMainThreadThatWaitsOutOfTheFrontIsNoFreeze() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = watch(url)
        #expect(watch.start())
        defer { watch.stop() }
        Thread.sleep(forTimeInterval: 0.6)
        #expect(watch.checks == 0, "it starts at rest")
        // It came to the front, and has not answered yet: a slow start.
        watch.resume()
        Thread.sleep(forTimeInterval: 0.6)
        #expect(watch.captures == 0)
        try await inFront(watch)
        watch.rest()
        try await Task.sleep(for: .milliseconds(200))
        let checks = watch.checks
        Thread.sleep(forTimeInterval: 0.6)
        #expect(watch.checks == checks, "at rest it does not even look")
        // Back, with nothing held against it.
        try await inFront(watch)
        #expect(watch.captures == 0 && watch.endedFreezes == 0)
    }

    @Test func aMainThreadThatStopsAtAReturnLeavesItsStackAndTheEndOfIt() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = watch(url)
        #expect(watch.start())
        defer { watch.stop() }
        try await inFront(watch)
        watch.rest()
        try await Task.sleep(for: .milliseconds(200))
        watch.resume()
        waitForReport(watch, captures: 1)
        #expect(watch.captures == 1)
        // The application leaves the front as the freeze ends.
        watch.rest()
        for _ in 0..<500 where watch.endedFreezes == 0 { try await Task.sleep(for: .milliseconds(20)) }
        #expect(watch.endedFreezes == 1)
        #expect(try lines(of: url).last?.hasPrefix("answered after ") == true)
        try await inFront(watch)
        #expect(watch.captures == 1 && watch.endedFreezes == 1, "it is over once")
    }

    /// The question that the main thread has not answered outlives the watch's own thread.
    @Test func aWatchStopsWithAQuestionOutstanding() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        for _ in 0..<20 {
            let watch = watch(url)
            #expect(watch.start())
            watch.resume()
            Thread.sleep(forTimeInterval: 0.02)
            watch.stop()
            Thread.sleep(forTimeInterval: 0.02)
            try await Task.sleep(for: .milliseconds(1))
        }
    }

    @Test func aFreezeInAFullRecordTakesThePlaceOfTheOnesBefore() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        // Less than one stack.
        let limit = 2048
        let watch = watch(url, limit: UInt(limit))
        #expect(watch.start())
        defer { watch.stop() }
        var freezes: [String] = []
        for freeze in 1...2 {
            // A freeze is told by its second.
            try await Task.sleep(for: .milliseconds(1100))
            try await inFront(watch)
            waitForReport(watch, captures: watch.captures + 1)
            for _ in 0..<500 where watch.endedFreezes < freeze { try await Task.sleep(for: .milliseconds(20)) }
            watch.rest()
            let data = try Data(contentsOf: url)
            #expect(data.count <= limit && data.count > limit - 128, "\(data.count) bytes")
            #expect(data.last == UInt8(ascii: "\n"))
            let lines = try lines(of: url)
            #expect(lines.first?.hasPrefix("main-thread-watch 1 started ") == true)
            #expect(lines[2].hasPrefix("thread 0 main "))
            freezes += lines.filter { $0.hasPrefix("freeze ") }
        }
        #expect(freezes.count == 2 && Set(freezes).count == 2, "\(freezes)")
    }

    @Test func theWatchCountsOnlyWhileTheApplicationIsInFront() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = watch(url)
        #expect(watch.start())
        defer { watch.stop() }
        let center = NotificationCenter()
        let observers = MainThreadWatchLaunch.follow(watch, center)
        defer { observers.forEach(center.removeObserver) }
        func looks(after name: Notification.Name) async throws -> Bool {
            center.post(name: name, object: nil)
            try await Task.sleep(for: .milliseconds(200))
            let checks = watch.checks
            try await Task.sleep(for: .milliseconds(500))
            return watch.checks > checks
        }
        #expect(try await !looks(after: UIApplication.willEnterForegroundNotification), "the launch is not over")
        #expect(try await looks(after: UIApplication.didBecomeActiveNotification))
        #expect(try await !looks(after: UIApplication.willResignActiveNotification))
        #expect(try await looks(after: UIApplication.willEnterForegroundNotification))
        #expect(try await looks(after: UIApplication.didBecomeActiveNotification))
    }

    @Test func aLaunchKeepsTheLastRecordThatHoldsAFreeze() throws {
        let directory = file()
        defer { try? FileManager.default.removeItem(at: directory) }
        // A new virtual machine's directory is made by its first launch.
        let url = MainThreadWatchLaunch.record(in: directory)
        let kept = directory.appendingPathComponent(BugReportAttachments.previousMainThreadRecord)
        for text in ["started 1\nfreeze one\n", "started 2\n", "started 3\nfreeze two\n"] {
            try text.write(to: url, atomically: true, encoding: .utf8)
            #expect(MainThreadWatchLaunch.record(in: directory) == url)
            #expect(try String(contentsOf: kept, encoding: .utf8).contains(text.contains("two") ? "two" : "one"))
        }
    }

    @Test func anAnsweringMainThreadLeavesNothingAndCostsLittle() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = watch(url)
        #expect(watch.start())
        watch.resume()
        for _ in 0..<500 where watch.checks < 20 { try await Task.sleep(for: .milliseconds(20)) }
        watch.stop()
        #expect(watch.checks >= 20)
        #expect(watch.captures == 0)
        #expect(try lines(of: url).count == 1, "the line that says when it started")
        // One check a second in the product: a millisecond each is a thousandth of a core.
        let milliseconds = Double(watch.checkNanoseconds) / Double(max(watch.checks, 1)) / 1e6
        print("main thread watch: \(milliseconds) ms per check over \(watch.checks) checks")
        #expect(milliseconds < 1)
    }
}
