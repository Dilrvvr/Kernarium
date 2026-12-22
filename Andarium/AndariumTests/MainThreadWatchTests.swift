// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import Synchronization
import Testing
import UIKit

@testable import Andarium

/// A system that refuses what a test says, and counts the memory it gave.
nonisolated private enum Refusing {
    enum Part: CaseIterable { case memory, semaphore, thread, room, place, file, write }

    static let blocks = Atomic(0)
    static let bytesLeft = Atomic(0)
    static let interrupted = Atomic(true)
    static let readings = Atomic(0)

    static func system(_ part: Part? = nil) -> AndariumMainThreadSystem {
        var system = andarium_main_thread_system()
        system.allocate = { Refusing.allocate($0) }
        system.deallocate = { memory in
            if memory != nil { Refusing.blocks.subtract(1, ordering: .relaxed) }
            free(memory)
        }
        switch part {
        case .memory: system.allocate = { _ in nil }
        case .semaphore: system.semaphore = { _ in KERN_RESOURCE_SHORTAGE }
        case .thread: system.thread = { _, _, _, _ in EAGAIN }
        // What a report needs is the one large piece.
        case .room: system.allocate = { $0 > 64 * 1024 ? nil : Refusing.allocate($0) }
        case .write: system.write = { _, _, _ in Refusing.fail(ENOSPC) }
        case .place, .file, nil: break
        }
        return system
    }

    /// A disk with room for `bytes`, whose first write is interrupted.
    static func disk(_ bytes: Int) -> AndariumMainThreadSystem {
        bytesLeft.store(bytes, ordering: .relaxed)
        interrupted.store(false, ordering: .relaxed)
        var system = system()
        system.write = { file, from, size in
            guard Refusing.interrupted.exchange(true, ordering: .relaxed) else { return Refusing.fail(EINTR) }
            let part = min(size, Refusing.bytesLeft.load(ordering: .relaxed))
            guard part > 0 else { return Refusing.fail(ENOSPC) }
            Refusing.bytesLeft.subtract(part, ordering: .relaxed)
            return Darwin.write(file, from, part)
        }
        return system
    }

    /// Its list of images is another one at each of the first `readings` that are made of it.
    static func images(changing readings: Int) -> AndariumMainThreadSystem {
        Refusing.readings.store(readings, ordering: .relaxed)
        var system = system()
        system.images = { list in
            guard andarium_main_thread_system().images(list) else { return false }
            let left = Refusing.readings.load(ordering: .relaxed)
            guard left > 0 else { return true }
            Refusing.readings.store(left - 1, ordering: .relaxed)
            list.pointee.infoArrayChangeTimestamp = UInt64(left)
            return true
        }
        return system
    }

    private static func allocate(_ size: Int) -> UnsafeMutableRawPointer? {
        blocks.add(1, ordering: .relaxed)
        return malloc(size)
    }

    private static func fail(_ code: Int32) -> Int {
        errno = code
        return -1
    }
}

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

    /// The stack of frame records in memory, each with the address of the next one and its caller. The first `own`
    /// of them are in the thread's own stack.
    private func walk(_ callers: [UInt64], link: UInt64, own: Int? = nil, mark: UInt64 = 0) -> [UInt64] {
        let records = UnsafeMutablePointer<UInt64>.allocate(capacity: callers.count * 2)
        defer { records.deallocate() }
        func address(_ index: Int) -> UInt64 { UInt64(UInt(bitPattern: records + 2 * index)) }
        for (index, caller) in callers.enumerated() {
            records[2 * index] = index + 1 < callers.count ? address(index + 1) | mark : 0
            records[2 * index + 1] = caller
        }
        // Room beyond the limit, for a walk that does not keep to it.
        var addresses = [UInt64](repeating: 0, count: Int(ANDARIUM_MAIN_THREAD_FRAMES) + 8)
        let count = andarium_main_thread_walk(
            1, link, address(0) | mark, address(0), address(own ?? callers.count), &addresses)
        return Array(addresses.prefix(count))
    }

    @Test func theLinkRegistersCallerStandsOnceInAStackAndARepeatedCallerEachTime() {
        #expect(walk([7, 8], link: 7) == [1, 7, 8], "the function that waits made a frame: its caller is in both")
        #expect(walk([8, 9], link: 7) == [1, 7, 8, 9])
        #expect(walk([7, 7, 7, 9], link: 7) == [1, 7, 7, 7, 9], "a function that calls itself")
    }

    /// An endless stack ends at the limit whatever it holds.
    @Test(arguments: [7, 8]) func anEndlessStackEndsAtTheLimit(caller: UInt64) {
        let stack = walk(Array(repeating: caller, count: 2048), link: 7)
        #expect(stack.count >= Int(ANDARIUM_MAIN_THREAD_FRAMES) - 1 && stack.count <= Int(ANDARIUM_MAIN_THREAD_FRAMES))
        #expect(stack.dropFirst(2).allSatisfy { $0 == caller })
    }

    /// A register that the guest uses, and a frame record that something else wrote, point anywhere.
    @Test func onlyRecordsInTheThreadsOwnStackAreFollowed() {
        #expect(walk([8, 9, 10], link: 7, own: 2) == [1, 7, 8, 9])
        #expect(walk([8, 9, 10], link: 7, own: 0) == [1, 7])
        let below = UnsafeMutablePointer<UInt64>.allocate(capacity: 4)
        defer { below.deallocate() }
        below.initialize(repeating: 8, count: 4)
        let address = UInt64(UInt(bitPattern: below))
        var addresses = [UInt64](repeating: 0, count: Int(ANDARIUM_MAIN_THREAD_FRAMES))
        #expect(andarium_main_thread_walk(1, 7, address, address + 16, address + 32, &addresses) == 2)
        #expect(andarium_main_thread_walk(1, 7, address, address, address + 8, &addresses) == 2, "half a record")
        below[0] = address
        #expect(andarium_main_thread_walk(1, 7, address, address, address + 32, &addresses) == 3, "it leads to itself")
    }

    /// The bits above an address hold a return address's signature, and Swift's mark of an asynchronous function in
    /// the address of its frame.
    @Test func aCallerIsWithoutItsSignatureAndAMarkedFrameIsFollowed() {
        let code = UInt64(UInt(bitPattern: dlsym(UnsafeMutableRawPointer(bitPattern: -2), "strlen")))
        let signed = code | 0x7F7F_8000_0000_0000
        #expect(walk([signed, signed, 9], link: signed, mark: 1 << 60) == [1, code, code, 9])
    }

    /// A device's list of images has the executable's path in one spelling and the frameworks' in the other.
    @Test(arguments: ["", "/private"], ["", "/private"])
    func whatIsInTheApplicationsFolderIsItsOwn(executable: String, image: String) {
        func ours(_ path: String) -> Bool {
            andarium_main_thread_ours(executable + "/var/A.app/A", image + path)
        }
        #expect(ours("/var/A.app/A") && ours("/var/A.app/Frameworks/B.framework/B"))
        #expect(ours("/var/Dead/temp/A.app/Frameworks/B.framework/B"), "an earlier installation's folder")
        #expect(!ours("/var/A.app2/B") && !ours("/var/BA.app/B") && !ours("/usr/lib/B.dylib"))
        #expect(!ours("/usr/lib/var/A.app/B.dylib"), "the folder's name in a system library's path")
        for unknown in ["", "/A", "A.app/A"] {
            #expect(!andarium_main_thread_ours(unknown, image + "/var/A.app/A"), "no folder is known")
            #expect(!andarium_main_thread_ours(executable + "/var/A.app/A", unknown))
        }
    }

    /// The end of a path is on a page that cannot be read, or beyond the room for it.
    @Test func aPathIsReadWholeOrNotAtAll() throws {
        let page = Int(getpagesize())
        let pages = try #require(mmap(nil, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0))
        try #require(pages != MAP_FAILED)
        defer { munmap(pages, 2 * page) }
        let whole = "/var/A.app/A"
        func path(at offset: Int, room: Int = 1024) -> String {
            var path = [CChar](repeating: 1, count: room)
            andarium_main_thread_path(UInt64(UInt(bitPattern: pages + offset)), &path, room)
            return path.firstIndex(of: 0).map { String(decoding: path[..<$0].map(UInt8.init), as: UTF8.self) }
                ?? "no end"
        }
        let size = whole.utf8.count + 1
        strcpy(pages + page - 5, whole)
        #expect(path(at: page - 5) == whole)
        #expect(path(at: page - 5, room: size) == whole && path(at: page - 5, room: size - 1).isEmpty)
        #expect(mprotect(pages + page, page, PROT_NONE) == 0)
        #expect(path(at: page - 5).isEmpty)
        strcpy(pages + page - size, whole)
        #expect(path(at: page - size) == whole, "it ends with the page")
        #expect(path(at: page).isEmpty)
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

    /// Calls `act` on another thread once the watch has written `captures` stacks, or never will.
    private func after(_ captures: UInt, of watch: AndariumMainThreadWatch, _ act: @escaping @Sendable () -> Void) {
        nonisolated(unsafe) let watch = watch
        Thread.detachNewThread {
            let deadline = Date().addingTimeInterval(30)
            while watch.captures < captures, Date() < deadline { usleep(20_000) }
            act()
        }
    }

    /// The main thread waits here until the watch has written what it waits in.
    @inline(never) private func waitForReport(_ watch: AndariumMainThreadWatch, captures: UInt) {
        let written = DispatchSemaphore(value: 0)
        after(captures, of: watch) { written.signal() }
        written.wait()
    }

    /// A watch that writes to `url`, at rest.
    private func watch(
        _ url: URL, limit: UInt = 256 * 1024, system: AndariumMainThreadSystem = andarium_main_thread_system()
    ) throws -> AndariumMainThreadWatch {
        let watch = try #require(AndariumMainThreadWatch(rule: quickRule(), limit: limit, system: system))
        #expect(watch.start(file: { url }))
        return watch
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
        let watch = try watch(url)
        defer { watch.stop() }
        // Its thread is another one of the application's, and waits.
        let other = file()
        defer { try? FileManager.default.removeItem(at: other) }
        let resting = try self.watch(other)
        defer { resting.stop() }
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
        #expect(lines.contains { $0.wholeMatch(of: /thread \d+ state 3/) != nil }, "\(lines)")
        let stack = lines[(main + 1)...].prefix { $0.hasPrefix("  ") }
        #expect(stack.first?.contains("libsystem_kernel.dylib+0x") == true, "\(stack)")
        #expect(stack.count > 5)
        #expect(lines.contains { $0.hasPrefix("name ") && $0.contains("semaphore_wait_trap") }, "\(stack)")
        #expect(lines.contains { $0.hasPrefix("name ") && $0.contains("waitForReport") }, "\(stack)")
        // An image is its file's name: the folders before it identify the installation.
        #expect(!lines.contains { $0.contains("/") })
        #expect(lines.contains { $0.hasPrefix("image Andarium") }, "and the application's own is there")
        // Every image of a stack has its load address and identifier.
        let images = Set(lines.filter { $0.hasPrefix("image ") }.map { $0.split(separator: " ")[1] })
        #expect(
            stack.allSatisfy { frame in
                images.contains { frame.contains(" \($0)+0x") }
            })
    }

    /// The images change while they are read for the first stack, and once more for the second.
    @Test func imagesThatChangeWhileTheyAreReadAreNotInTheRecord() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = try watch(url, system: Refusing.images(changing: 7))
        defer { watch.stop() }
        try await inFront(watch)
        waitForReport(watch, captures: 2)
        let lines = try lines(of: url)
        let second = try #require(lines.firstIndex { $0.hasPrefix("still ") })
        let first = lines[1..<second]
        #expect(first.first?.hasPrefix("freeze ") == true)
        #expect(first.dropFirst().first == "the images changed while they were read")
        #expect(first.dropFirst(2).map { $0.hasPrefix("thread 0 main ") } == [true], "\(first)")
        #expect(lines[(second + 1)...].contains { $0.hasPrefix("image Andarium") }, "it is read again: \(lines)")
        #expect(lines[second + 1].hasPrefix("thread 0 main ") && lines[second + 2].hasPrefix("  0 "))
    }

    /// A thread that runs is not stopped, so its record says no more than where it stood.
    @Test func aBusyMainThreadLeavesThePlaceWhereItStood() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = try watch(url)
        defer { watch.stop() }
        try await inFront(watch)
        let end = ContinuousClock.now + .seconds(30)
        while watch.captures < 3, ContinuousClock.now < end {}
        #expect(watch.captures == 3)
        let lines = try lines(of: url)
        // Without a processor for as long as one of the readings took, its stack did stand still.
        let moving = lines.indices.filter { lines[$0].hasPrefix("thread 0 main ") && lines[$0].hasSuffix(" moving") }
        #expect(!moving.isEmpty, "\(lines)")
        #expect(moving.allSatisfy { (1...2).contains(lines[($0 + 1)...].prefix { $0.hasPrefix("  ") }.count) })
    }

    /// The start of the application, and all it does while it is not in front.
    @Test func aMainThreadThatWaitsOutOfTheFrontIsNoFreeze() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = try watch(url)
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
        let watch = try watch(url)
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
        let blocks = Refusing.blocks.load(ordering: .relaxed)
        for _ in 0..<20 {
            let watch = try watch(url, system: Refusing.system())
            watch.resume()
            Thread.sleep(forTimeInterval: 0.02)
            watch.stop()
            Thread.sleep(forTimeInterval: 0.02)
            try await Task.sleep(for: .milliseconds(1))
        }
        try await memoryIsBack(blocks)
        // By the second check while the main thread waits, a question is out that it has not heard.
        var last: AndariumMainThreadWatch? = try watch(url, system: Refusing.system())
        try await inFront(#require(last))
        let checks = last?.checks ?? 0
        for _ in 0..<500 where (last?.checks ?? 0) < checks + 2 { Thread.sleep(forTimeInterval: 0.01) }
        last?.stop()
        last = nil
        for _ in 0..<500 where Refusing.blocks.load(ordering: .relaxed) > blocks + 1 {
            Thread.sleep(forTimeInterval: 0.01)
        }
        Thread.sleep(forTimeInterval: 0.05)
        #expect(Refusing.blocks.load(ordering: .relaxed) == blocks + 1, "the question holds what it answers in")
        try await memoryIsBack(blocks)
    }

    @Test func aFreezeInAFullRecordTakesThePlaceOfTheOnesBefore() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        // Less than one stack.
        let limit = 2048
        let watch = try watch(url, limit: UInt(limit))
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
        let watch = try watch(url)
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

    /// The offset of `address` in its image, as a line of the record has it.
    private func offset(of address: UnsafeRawPointer) throws -> String {
        var info = Dl_info()
        try #require(dladdr(address, &info) != 0)
        let image = URL(filePath: String(cString: try #require(info.dli_fname))).lastPathComponent
        return " \(image)+0x" + String(address - UnsafeRawPointer(try #require(info.dli_fbase)), radix: 16)
    }

    /// The main thread waits here for one report, with `caller` in a frame record that `next` comes after.
    private func waitForReport(
        _ watch: AndariumMainThreadWatch, under caller: UnsafeRawPointer, next: UnsafeRawPointer? = nil
    ) {
        var told = semaphore_t()
        #expect(semaphore_create(mach_task_self_, &told, SYNC_POLICY_FIFO, 0) == KERN_SUCCESS)
        defer { semaphore_destroy(mach_task_self_, told) }
        let semaphore = told
        after(1, of: watch) { semaphore_signal(semaphore) }
        andarium_test_wait_under_forged_frame(told, caller, next)
        #expect(watch.captures == 1)
    }

    /// An image can have data between its instructions. This one has no name either, not that of a folder in the part
    /// of its path that can be read.
    @Test(arguments: [0, 1, 2]) func dataBetweenInstructionsIsNoCaller(place: Int) async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        var system = andarium_main_thread_system()
        system.images = { andarium_test_forged_images($0) }
        let watch = try watch(url, system: system)
        defer { watch.stop() }
        try await inFront(watch)
        waitForReport(watch, under: andarium_test_forged_place(Int32(place)))
        let lines = try lines(of: url)
        #expect(lines[1].hasPrefix("freeze ") && lines[2].hasPrefix("thread 0 main "))
        let count = place == 1 ? 0 : 1
        #expect(lines.count { $0.wholeMatch(of: #/  \d+ \+0x[0-9a-f]+/#) != nil } == count, "\(lines)")
        #expect(lines.count { $0.wholeMatch(of: /image  0x[0-9a-f]+ [0-]+/) != nil } == count, "\(lines)")
    }

    /// A record of the stack names as a caller what is none: a literal, or the middle of an instruction. In the second
    /// case the record after it is not in the stack, and names a function.
    @Test(arguments: [false, true]) func onlyCodeAndOnlyTheThreadsOwnRecordsAreWritten(leaves: Bool) async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = try watch(url)
        defer { watch.stop() }
        try await inFront(watch)
        let text: StaticString = "a literal beside the code, long enough for an aligned address in it"
        let literal = UnsafeRawPointer(text.utf8Start).alignedUp(toMultipleOf: 16)
        let function = try #require(dlsym(UnsafeMutableRawPointer(bitPattern: -2), "strlen"))
        let elsewhere = UnsafeMutablePointer<UInt>.allocate(capacity: 2)
        defer { elsewhere.deallocate() }
        elsewhere[0] = 0
        elsewhere[1] = UInt(bitPattern: function)
        let middle = UnsafeRawPointer(function) + 1
        waitForReport(watch, under: leaves ? middle : literal, next: leaves ? elsewhere : nil)
        let lines = try lines(of: url)
        let main = try #require(lines.firstIndex { $0.hasPrefix("thread 0 main ") })
        let stack = lines[(main + 1)...].prefix { $0.hasPrefix("  ") }
        #expect(stack.count >= 2 && stack.dropFirst().first?.hasPrefix("  1 ") == true, "\(stack)")
        let absent = try [offset(of: literal), offset(of: middle), offset(of: function)]
        #expect(!stack.contains { line in absent.contains { line.hasSuffix($0) } }, "\(stack)")
        #expect(stack.count == 2 || !leaves, "\(stack)")
        #expect(stack.count > 5 || leaves, "the records after it are the thread's own: \(stack)")
    }

    // MARK: What the system refuses

    @Test(arguments: Refusing.Part.allCases)
    fileprivate func whatTheSystemRefusesLeavesTheApplicationAsItWas(part: Refusing.Part) async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        if part != .file { try "of the last launch\n".write(to: url, atomically: true, encoding: .utf8) }
        let blocks = Refusing.blocks.load(ordering: .relaxed)
        do {
            let place: URL? =
                switch part {
                case .place: nil
                case .file: url.appendingPathComponent("no folder")
                default: url
                }
            let watch = AndariumMainThreadWatch(
                rule: quickRule(), limit: 256 * 1024, system: Refusing.system(part))
            #expect((watch == nil) == (part == .memory || part == .semaphore))
            #expect(watch?.start(file: { place }) != (part == .thread))
            // The application says what it always says.
            watch?.resume()
            try await Task.sleep(for: .milliseconds(200))
            Thread.sleep(forTimeInterval: 0.5)
            watch?.rest()
            watch?.resume()
            #expect(watch?.recording != true && (watch?.checks ?? 0) == 0 && (watch?.captures ?? 0) == 0)
        }
        try await memoryIsBack(blocks)
        #expect(openFiles(at: url) == 0)
        if part != .file {
            #expect(try String(contentsOf: url, encoding: .utf8) == (part == .write ? "" : "of the last launch\n"))
        }
    }

    /// The watches that are over hold none of the memory they were given.
    private func memoryIsBack(_ blocks: Int) async throws {
        for _ in 0..<500 where Refusing.blocks.load(ordering: .relaxed) != blocks {
            try await Task.sleep(for: .milliseconds(20))
        }
        #expect(Refusing.blocks.load(ordering: .relaxed) == blocks)
    }

    private func openFiles(at url: URL) -> Int {
        let wanted = url.resolvingSymlinksInPath().path
        return (0..<getdtablesize()).count { descriptor in
            var path = [CChar](repeating: 0, count: Int(MAXPATHLEN))
            guard fcntl(descriptor, F_GETPATH, &path) == 0 else { return false }
            return URL(filePath: String(cString: path)).resolvingSymlinksInPath().path == wanted
        }
    }

    /// The disk fills up in the middle of a stack, at one of the two sizes in the middle of a line.
    @Test(arguments: [333, 334]) func aFullDiskLeavesWholeLinesAndIsTheEndOfTheRecord(room: Int) async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let watch = try watch(url, system: Refusing.disk(room))
        defer { watch.stop() }
        try await inFront(watch)
        #expect(watch.recording, "an interrupted write is made again")
        Thread.sleep(forTimeInterval: 1.5)
        #expect(watch.captures == 0 && !watch.recording)
        let data = try Data(contentsOf: url)
        #expect(data.last == UInt8(ascii: "\n") && data.count <= room && data.count > room - 128, "\(data.count) bytes")
        #expect(try lines(of: url).contains { $0.hasPrefix("freeze ") })
        // There is room again, and it stays at rest.
        Refusing.bytesLeft.store(1 << 20, ordering: .relaxed)
        let checks = watch.checks
        watch.resume()
        Thread.sleep(forTimeInterval: 0.6)
        #expect(watch.checks == checks)
        #expect(try Data(contentsOf: url) == data)
    }

    @Test func aRecordThatDoesNotReachTheDiskIsTheEndToo() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        var system = andarium_main_thread_system()
        system.synchronize = { _ in -1 }
        let watch = try watch(url, system: system)
        defer { watch.stop() }
        try await inFront(watch)
        Thread.sleep(forTimeInterval: 0.6)
        #expect(watch.captures == 0 && !watch.recording)
    }

    /// The files of the last launch are read, moved and opened while the main thread does something else.
    @Test func theStartDoesNoFileWorkOnTheMainThread() async throws {
        let url = file()
        defer { try? FileManager.default.removeItem(at: url) }
        let started = DispatchSemaphore(value: 0)
        let watch = try #require(AndariumMainThreadWatch(rule: quickRule(), limit: 256 * 1024))
        defer { watch.stop() }
        #expect(
            watch.start(file: {
                !Thread.isMainThread && started.wait(timeout: .now() + 5) == .success ? url : nil
            }))
        #expect(!FileManager.default.fileExists(atPath: url.path))
        started.signal()
        try await inFront(watch)
        #expect(watch.recording)
    }

    /// Something is in the way of the kept record, or this launch may not read the last one.
    @Test(arguments: [true, false]) func aRecordThatCannotBePutAsideStays(readable: Bool) throws {
        let directory = file()
        defer { try? FileManager.default.removeItem(at: directory) }
        let url = try #require(MainThreadWatchLaunch.record(in: directory))
        let freeze = "started 1\nfreeze one\n"
        try freeze.write(to: url, atomically: true, encoding: .utf8)
        if readable {
            let kept = directory.appendingPathComponent(BugReportAttachments.previousMainThreadRecord)
            try FileManager.default.createDirectory(at: kept, withIntermediateDirectories: false)
        } else {
            #expect(chmod(url.path, 0) == 0)
        }
        #expect(MainThreadWatchLaunch.record(in: directory) == nil)
        #expect(chmod(url.path, 0o600) == 0)
        #expect(try String(contentsOf: url, encoding: .utf8) == freeze)
    }

    @Test func aLaunchKeepsTheLastRecordThatHoldsAFreeze() throws {
        let directory = file()
        defer { try? FileManager.default.removeItem(at: directory) }
        // A new virtual machine's directory is made by its first launch.
        let url = try #require(MainThreadWatchLaunch.record(in: directory))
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
        let watch = try watch(url)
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
