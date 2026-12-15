// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import Testing

@testable import AndariumCore

/// The runtime's graphics slot as Andarium reads and exports it: the golden
/// fixture the runtime's own test checks its writer against
/// (`tests/unit/andarium/fixtures/graphics-slot-golden.txt`), so the two sides
/// agree on the format from one file.
struct GraphicsWaitRecordTests {
    static func golden() throws -> String {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/graphics-slot-golden.txt")
        return try String(contentsOf: url, encoding: .utf8)
    }

    /// A whole layout 9 record: the memory slot, the stall, network, storage
    /// and camera slots never written, the graphics slot and the state.
    static func record(
        graphics slot: String, state: String = "state running\nend running\nstatus 0\npid 77\n"
    ) -> String {
        var memory = "uml-session 9\nmemory at 1794114290 footprint 2147483648 peak 2415919104\n"
        memory += String(repeating: " ", count: 8191 - memory.utf8.count) + "\n"
        return memory + NetworkRecordTests.padded("", to: 4096) + NetworkRecordTests.padded("", to: 512)
            + NetworkRecordTests.padded("", to: 256) + NetworkRecordTests.padded("", to: 1024)
            + NetworkRecordTests.padded(slot, to: GraphicsWaitRecord.maximumBytes) + state
    }

    @Test func theGoldenSlotParses() throws {
        let slot = try Self.golden()
        let record = try #require(GraphicsWaitRecord(text: slot))
        #expect(record.stalls == 1 && record.slowCalls == 2)
        #expect(record.text == slot)
    }

    @Test func aLayout9RecordCarriesTheSlotWithoutItsPadding() throws {
        let slot = try Self.golden()
        let session = try #require(SessionRecord(text: Self.record(graphics: slot)))
        #expect(session.graphics?.text == slot)
        // The slot's lines are none of the session's own fields.
        #expect(session.running && session.end == "running" && session.processID == 77)
        #expect(session.message == nil && session.stalls == nil && session.network == nil)
        // A slot as long as the runtime's, with no padding left, is read too.
        let line = "stall 1, 3 s snapshot: 2023-11-14T22:13:20Z, at 1.000 s, the guest had waited 3.000 s\n"
        var full = slot
        while full.utf8.count + line.utf8.count <= GraphicsWaitRecord.maximumBytes { full += line }
        full += String(repeating: " ", count: GraphicsWaitRecord.maximumBytes - 1 - full.utf8.count) + "\n"
        let long = try #require(SessionRecord(text: Self.record(graphics: String(full.dropLast()))))
        #expect(long.graphics?.stalls == 1 && long.processID == 77)
        #expect((long.graphics?.text.utf8.count ?? 0) <= GraphicsWaitRecord.maximumBytes)
    }

    @Test func aRecordWithoutTheSlotMakesNoClaim() throws {
        #expect(GraphicsWaitRecord(text: "") == nil)
        #expect(GraphicsWaitRecord(text: "graphics waits of this session, cut") == nil)
        // The kernel's quoted output is not the record's own lines.
        #expect(GraphicsWaitRecord(text: "state running\nkernel-output\n" + (try Self.golden())) == nil)
        // An earlier layout has no graphics slot.
        let earlier = try #require(SessionRecord(text: "uml-session 8\nstate running\nend running\n"))
        #expect(earlier.graphics == nil)
    }

    @Test func theLargestRecordTheRuntimeWritesIsRead() throws {
        var largest = Self.record(graphics: try Self.golden())
        largest += "kernel-output\n"
        largest += String(repeating: "k", count: 35584 - largest.utf8.count)
        #expect(largest.utf8.count == 35584 && SessionRecord.maximumBytes >= 35584)
        #expect(SessionRecord(text: largest)?.graphics?.stalls == 1)
    }

    @Test func theWaitsAreAnEntryOfTheBugReport() throws {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-graphics-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let current = directory.appendingPathComponent(BugReportAttachments.sessionRecord)
        try Self.record(graphics: try Self.golden()).write(to: current, atomically: true, encoding: .utf8)
        let entries = BugReportAttachments.entries(from: directory, containers: [])
        #expect(entries.map(\.name) == ["andarium/session-current.txt", "andarium/graphics.txt"])
        let words = String(decoding: try #require(entries.last).data, as: UTF8.self)
        #expect(words.contains("== The current session (process 77) =="))
        #expect(words.contains("== The previous session ==") && words.contains("There is no record."))
        // Every event carries the wall clock's time.
        #expect(words.contains("\nstall 1, 3 s snapshot: 2023-11-14T22:13:24Z, at 4.500 s"))
        #expect(words.contains("\nslow call: ended 2023-11-14T22:13:21Z; began at 0.000 s"))
        // A wait on the driver's queue comes with the thread that was at a job.
        #expect(words.contains("\n a driver thread at a job then, the threaded context's worker (running, stack 3)"))
        #expect(words.contains("stacks of the driver's threads then at a job follow its own."))
        // A Vulkan context's ring thread held in one command.
        #expect(words.contains("\nring thread in one command: thread 1, of Vulkan context 4, noticed "))
        #expect(words.contains("\n in a Metal compile: yes\n where the ring thread was (waiting, stack "))
        #expect(words.contains("The guest's apps draw through") && words.contains("a ring thread. One that has used"))
        // The runtime's own text, whole.
        #expect(words.contains(try Self.golden().trimmingCharacters(in: .newlines)))
        #expect(entries[1].data.count <= 2 * GraphicsWaitRecord.maximumBytes + 4096)
        // The raw record holds the slot as well.
        #expect(String(decoding: entries[0].data, as: UTF8.self).contains("stall 1, 15 s snapshot:"))

        // A session in which nothing waited says so.
        let quiet = "graphics waits of this session, which began at 2026-11-08T06:25:00Z, last written at 2026-11-08T06:25:00Z\n"
            + "Seconds below are counted from the guest's start and, like the durations, leave out time the device slept.\n"
            + "stalls: 0, service calls of 1 s or longer: 0\n"
        try Self.record(graphics: quiet).write(to: current, atomically: true, encoding: .utf8)
        let nothing = BugReportAttachments.entries(from: directory, containers: [])
        let said = String(decoding: try #require(nothing.last).data, as: UTF8.self)
        #expect(said.contains("stalls: 0, service calls of 1 s or longer: 0"))

        // A runtime from before layout 9 has no graphics waits to report.
        try "uml-session 8\nstate running\nend running\n".write(to: current, atomically: true, encoding: .utf8)
        #expect(BugReportAttachments.entries(from: directory, containers: []).map(\.name)
            == ["andarium/session-current.txt"])
    }
}
