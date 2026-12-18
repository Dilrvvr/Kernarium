// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Synchronization
import Testing

@testable import AndariumCore

/// What the start record keeps of an uncaught exception, which the system's
/// crash report of the process's end says only as "abort() called".
struct UncaughtExceptionRecordTests {
    private func scratch() throws -> URL {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-exception-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        return directory
    }

    private func start(
        engine: StartRecord.Engine? = .jit, orphaned: Bool = false, exception: StartRecord.UncaughtException? = nil
    ) -> StartRecord {
        StartRecord(
            translatedLibraries: .on, engine: engine, processID: 7, at: Date(timeIntervalSince1970: 100),
            orphaned: orphaned, hosted: false, jit: .used, jitChoice: .asked, exception: exception)
    }

    private static let name = "NSGenericException"
    private static let reason = "Unable to activate constraint with anchors that have no common ancestor"

    // MARK: The record

    @Test func theRecordSaysTheExceptionAndKeepsTheOrphanMarkLast() throws {
        let exception = StartRecord.UncaughtException(name: Self.name, reason: Self.reason)
        let record = start(orphaned: true, exception: exception)
        #expect(record.text.contains("exception \(Self.name)\nreason \(Self.reason)\n"))
        #expect(record.text.hasSuffix("orphan 1\n"))
        #expect(StartRecord(text: record.text) == record)

        let directory = try scratch()
        defer { try? FileManager.default.removeItem(at: directory) }
        let url = directory.appendingPathComponent(BugReportAttachments.startRecord)
        #expect(record.write(to: url))
        #expect(StartRecord.read(at: url)?.exception == exception)

        // A start that no exception ended says none, and an exception that
        // carries no reason says no reason.
        #expect(!start().text.contains("exception"))
        #expect(StartRecord(text: start().text)?.exception == nil)
        let bare = start(exception: .init(name: Self.name, reason: nil))
        #expect(bare.text.contains("exception \(Self.name)\n") && !bare.text.contains("reason"))
        #expect(StartRecord(text: bare.text) == bare)
    }

    @Test func aNameAndAReasonAreOneShortLineEach() throws {
        let messy = StartRecord.UncaughtException(
            name: " NS\nGeneric\tException\r\n", reason: "first\nsecond\u{0}\u{7}  third\u{2028}fourth\n")
        #expect(messy.name == "NS Generic Exception")
        #expect(messy.reason == "first second third fourth")
        #expect(StartRecord(text: start(exception: messy).text)?.exception == messy)

        // A line that is not there is not kept as one, and a name is always there.
        #expect(StartRecord.UncaughtException(name: "", reason: " \n ").name == "unnamed")
        #expect(StartRecord.UncaughtException(name: "x", reason: " \n ").reason.isEmpty)
        #expect(
            StartRecord(text: start(exception: .init(name: "x", reason: "\n")).text)?.exception?.reason.isEmpty == true)

        // A line too long is cut at a character, never inside one, and says so.
        let long = StartRecord.UncaughtException(
            name: String(repeating: "n", count: 400), reason: String(repeating: "é", count: 400))
        #expect(long.name.utf8.count <= StartRecord.UncaughtException.maximumNameBytes && long.name.hasSuffix("..."))
        #expect(
            long.reason.utf8.count <= StartRecord.UncaughtException.maximumReasonBytes && long.reason.hasSuffix("..."))
        #expect(long.reason.dropLast(3).allSatisfy { $0 == "é" })
        let wide = StartRecord.UncaughtException(name: "x", reason: String(repeating: "👩‍👩‍👧‍👦", count: 100))
        #expect(wide.reason.utf8.count <= StartRecord.UncaughtException.maximumReasonBytes)
        #expect(wide.reason.dropLast(3).allSatisfy { $0 == "👩‍👩‍👧‍👦" })

        // The longest exception still leaves a record the app reads back.
        let whole = StartRecord(
            translatedLibraries: .unavailable, engine: .gadgets, processID: Int.max,
            at: Date(timeIntervalSince1970: 9_999_999_999),
            orphaned: true, hosted: true, jit: .used, jitChoice: .remembered, exception: long)
        #expect(whole.text.utf8.count <= StartRecord.maximumBytes)
        #expect(StartRecord(text: whole.text) == whole)
    }

    // MARK: Noting it

    @Test func noteAddsTheExceptionToTheRecordAndKeepsTheRest() throws {
        let directory = try scratch()
        defer { try? FileManager.default.removeItem(at: directory) }
        let url = directory.appendingPathComponent(BugReportAttachments.startRecord)
        let record = start(orphaned: true)
        #expect(record.write(to: url))
        #expect(UncaughtExceptionNote.note(name: Self.name, reason: Self.reason, in: url))
        var expected = record
        expected.exception = .init(name: Self.name, reason: Self.reason)
        #expect(StartRecord.read(at: url) == expected)
        // A second exception (one raised while the first is handled) replaces
        // the first: the record is one process's.
        #expect(UncaughtExceptionNote.note(name: "Second", reason: nil, in: url))
        #expect(StartRecord.read(at: url)?.exception == .init(name: "Second", reason: nil))
        #expect(StartRecord.read(at: url)?.processID == 7)
    }

    @Test func noteAddsToNoRecordThatIsNotThere() throws {
        let directory = try scratch()
        defer { try? FileManager.default.removeItem(at: directory) }
        let url = directory.appendingPathComponent(BugReportAttachments.startRecord)
        #expect(!UncaughtExceptionNote.note(name: Self.name, reason: Self.reason, in: url))
        #expect(!FileManager.default.fileExists(atPath: url.path))
        // Nor does it make a record out of a file that is none.
        try "not a record\n".write(to: url, atomically: true, encoding: .utf8)
        #expect(!UncaughtExceptionNote.note(name: Self.name, reason: Self.reason, in: url))
        #expect(try String(contentsOf: url, encoding: .utf8) == "not a record\n")
    }

    @Test func aRecordThatCannotBeReplacedIsLeftAsItWas() throws {
        let directory = try scratch()
        defer {
            try? FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: directory.path)
            try? FileManager.default.removeItem(at: directory)
        }
        let url = directory.appendingPathComponent(BugReportAttachments.startRecord)
        let record = start()
        #expect(record.write(to: url))
        // No file can be made in a folder that cannot be written, and the
        // replacement is made as one.
        try FileManager.default.setAttributes([.posixPermissions: 0o555], ofItemAtPath: directory.path)
        let writable = FileManager.default.isWritableFile(atPath: directory.path)
        try #require(!writable, "the folder is writable (running as the superuser?)")
        #expect(!UncaughtExceptionNote.note(name: Self.name, reason: Self.reason, in: url))
        #expect(StartRecord.read(at: url) == record)
    }

    // MARK: The bug report

    @Test func theBugReportCarriesTheExceptionAndCleansAPathOfTheContainer() throws {
        let directory = try scratch()
        defer { try? FileManager.default.removeItem(at: directory) }
        let container = directory.appendingPathComponent("Container").path
        let url = directory.appendingPathComponent(BugReportAttachments.startRecord)
        #expect(start().write(to: url))
        #expect(
            UncaughtExceptionNote.note(
                name: Self.name, reason: "Unable to open \(container)/Library/data.img for writing", in: url))
        let entries = BugReportAttachments.entries(from: directory, containers: [container])
        let entry = try #require(entries.first { $0.name.hasPrefix("andarium/start-current") })
        let text = String(decoding: entry.data, as: UTF8.self)
        #expect(text.contains("exception \(Self.name)\n"))
        #expect(text.contains("reason Unable to open <container>/Library/data.img for writing\n"))
        #expect(!text.contains(container))
        // The rest of the record reads as it did.
        #expect(StartRecord(text: text)?.processID == 7)
    }

    // MARK: The handler

    /// What the handler that was there before it was given, for the one test
    /// that installs; a function that is no closure cannot capture.
    private static let chained = Mutex<[String]>([])

    @Test func theInstalledHandlerNotesTheExceptionAndThenRunsTheOneBeforeIt() throws {
        let directory = try scratch()
        defer { try? FileManager.default.removeItem(at: directory) }
        let url = directory.appendingPathComponent(BugReportAttachments.startRecord)
        let record = start()
        #expect(record.write(to: url))

        let saved = NSGetUncaughtExceptionHandler()
        defer { NSSetUncaughtExceptionHandler(saved) }
        NSSetUncaughtExceptionHandler { exception in
            UncaughtExceptionRecordTests.chained.withLock { $0.append(exception.name.rawValue) }
        }
        UncaughtExceptionNote.install(startRecord: url)
        let handler = try #require(NSGetUncaughtExceptionHandler())
        // The handler takes the exception as UIKit hands it over: raised
        // objects are handed over after they were thrown, and this one has
        // not been.
        handler(NSException(name: NSExceptionName(Self.name), reason: Self.reason))
        #expect(StartRecord.read(at: url)?.exception == .init(name: Self.name, reason: Self.reason))
        #expect(StartRecord.read(at: url)?.processID == 7)
        #expect(Self.chained.withLock { $0 } == [Self.name])

        // A second start of the session names its own record, and the handler
        // stays the one in place.
        let next = directory.appendingPathComponent("next.txt")
        #expect(start(engine: .gadgets).write(to: next))
        UncaughtExceptionNote.install(startRecord: next)
        handler(NSException(name: NSExceptionName("Later"), reason: nil))
        #expect(StartRecord.read(at: next)?.exception == .init(name: "Later", reason: nil))
        #expect(StartRecord.read(at: url)?.exception?.name == Self.name)
        #expect(Self.chained.withLock { $0 } == [Self.name, "Later"])
    }
}
