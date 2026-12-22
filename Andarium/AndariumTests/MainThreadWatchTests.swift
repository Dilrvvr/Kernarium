// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import Testing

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

    @Test func aBlockedMainThreadLeavesItsStack() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = AndariumMainThreadWatch(file: url, rule: quickRule(), symbolNames: true)
        #expect(watch.start())
        defer { watch.stop() }
        // The watch begins when the main thread has answered once.
        while watch.checks < 3 { try await Task.sleep(for: .milliseconds(20)) }
        waitForReport(watch, captures: 3)
        #expect(watch.captures == 3)
        for _ in 0..<500 where watch.endedFreezes == 0 { try await Task.sleep(for: .milliseconds(20)) }
        #expect(watch.endedFreezes == 1)

        let text = try String(contentsOf: url, encoding: .utf8)
        let lines = text.split(separator: "\n").map(String.init)
        #expect(lines.filter { $0.hasPrefix("freeze ") }.count == 1)
        #expect(lines.filter { $0.hasPrefix("still ") }.count == 2)
        #expect(lines.contains { $0.hasPrefix("answered after ") })
        // The stack goes from the wait in the kernel down to this function.
        let main = try #require(lines.firstIndex { $0.hasPrefix("thread 0 main ") })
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

    @Test func anAnsweringMainThreadLeavesNothingAndCostsLittle() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = AndariumMainThreadWatch(file: url, rule: quickRule(), symbolNames: false)
        #expect(watch.start())
        // The watch keeps the words' address, so they are a static string's.
        ("active" as StaticString).withUTF8Buffer { words in
            watch.note(UnsafeRawPointer(words.baseAddress!).assumingMemoryBound(to: CChar.self))
        }
        for _ in 0..<500 where watch.checks < 20 { try await Task.sleep(for: .milliseconds(20)) }
        watch.stop()
        #expect(watch.checks >= 20)
        #expect(watch.captures == 0)
        let text = try String(contentsOf: url, encoding: .utf8)
        #expect(text.contains(" active\n"))
        #expect(!text.contains("freeze"))
        // One check a second in the product: a millisecond each is a thousandth of a core.
        let milliseconds = Double(watch.checkNanoseconds) / Double(max(watch.checks, 1)) / 1e6
        print("main thread watch: \(milliseconds) ms per check over \(watch.checks) checks")
        #expect(milliseconds < 1)
    }
}
