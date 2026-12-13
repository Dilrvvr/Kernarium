// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// The one write of a new guest's default speech engine
/// (`SpeechDefaultWriter`), with a closure's stand-in for the guest's shell.
@MainActor
struct SpeechDefaultWriterTests {
    private struct Lost: Error {}

    /// The guest's shell: what it was asked, and what it answers.
    @MainActor
    private final class FakeShell {
        var commands: [String] = []
        var setting = "null\n"
        var status = 0
        /// The commands whose answer never comes.
        var lost: Set<String> = []
        var onRead: @MainActor () async -> Void = {}

        func run(_ command: String, _: Duration) async throws -> ShellResult {
            commands.append(command)
            if command == SpeechDefaultWrite.read { await onRead() }
            if lost.contains(command) { throw Lost() }
            return ShellResult(stdout: Data(setting.utf8), exitCode: status)
        }
    }

    private let shell = FakeShell()
    private let asked = [SpeechDefaultWrite.read, SpeechDefaultWrite.write]

    /// An instance's directory: of a new guest with its marker, or of one an earlier version made.
    private func instance(new: Bool = true) throws -> InstanceFiles {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("speech-default-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let files = InstanceFiles(directory: directory)
        if new { try Data().write(to: files.speechDefault) }
        return files
    }

    private func apply(
        _ files: InstanceFiles, _ writer: SpeechDefaultWriter? = nil,
        offered: Bool = true, passed: Bool = true, canAskGuest: @MainActor () -> Bool = { true }
    ) async {
        await (writer ?? SpeechDefaultWriter()).apply(
            in: files, offered: offered, passed: passed, canAskGuest: canAskGuest, shell: shell.run)
    }

    @Test func aNewGuestGetsItsDefaultOnce() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        let writer = SpeechDefaultWriter()
        await apply(files, writer)
        #expect(shell.commands == asked)
        #expect(!files.speechDefaultPending)
        await apply(files, writer)
        await apply(files)
        #expect(shell.commands == asked)
    }

    @Test func aGuestAnEarlierVersionMadeIsNeverAsked() async throws {
        let files = try instance(new: false)
        defer { try? FileManager.default.removeItem(at: files.directory) }
        await apply(files)
        #expect(shell.commands.isEmpty)
    }

    @Test func aSettingSomeoneChoseClosesTheGuestWithoutAWrite() async throws {
        for chosen in ["com.reecedunn.espeak\n", "other.engine\n", ""] {
            let files = try instance()
            defer { try? FileManager.default.removeItem(at: files.directory) }
            shell.commands = []
            shell.setting = chosen
            await apply(files)
            #expect(shell.commands == [SpeechDefaultWrite.read], "\(chosen)")
            #expect(!files.speechDefaultPending, "\(chosen)")
            shell.setting = "null\n"
            await apply(files)
            #expect(shell.commands == [SpeechDefaultWrite.read], "\(chosen)")
        }
    }

    @Test func aMarkerThatCannotBeRemovedMeansNothingIsSent() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        try FileManager.default.setAttributes([.posixPermissions: 0o500], ofItemAtPath: files.directory.path)
        defer { try? FileManager.default.setAttributes([.posixPermissions: 0o700], ofItemAtPath: files.directory.path) }
        await apply(files)
        #expect(shell.commands == [SpeechDefaultWrite.read])
        #expect(files.speechDefaultPending)
    }

    @Test func aWriteWhoseAnswerIsLostIsNotSentAgain() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        shell.lost = [SpeechDefaultWrite.write]
        await apply(files)
        #expect(shell.commands == asked)
        #expect(!files.speechDefaultPending)
        shell.lost = []
        await apply(files)
        #expect(shell.commands == asked)
    }

    @Test func aShellThatDoesNotAnswerSpendsNothing() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        shell.lost = [SpeechDefaultWrite.read]
        await apply(files)
        #expect(files.speechDefaultPending)
        shell.lost = []
        shell.status = 1
        await apply(files)
        #expect(files.speechDefaultPending)
        #expect(shell.commands == [SpeechDefaultWrite.read, SpeechDefaultWrite.read])
        shell.status = 0
        shell.commands = []
        await apply(files)
        #expect(shell.commands == asked)
    }

    @Test func nothingIsWrittenUntilSpeechIsOfferedAndItsCheckPassed() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        await apply(files, offered: false)
        await apply(files, passed: false)
        #expect(shell.commands.isEmpty)
        #expect(files.speechDefaultPending)
        // A later start of the same guest, the check passed.
        await apply(files)
        #expect(shell.commands == asked)
    }

    @Test func theGuestMadeAfterAnEraseGetsItsOwn() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        await apply(files)
        try files.removeAll()
        try Data().write(to: files.speechDefault)
        await apply(files)
        #expect(shell.commands == asked + asked)
    }

    @Test func aGuestThatCannotBeAskedIsNotAsked() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        await apply(files, canAskGuest: { false })
        #expect(shell.commands.isEmpty)
        // It stops being askable between the read and the write.
        var askable = true
        shell.onRead = { askable = false }
        await apply(files, canAskGuest: { askable })
        #expect(shell.commands == [SpeechDefaultWrite.read])
        #expect(files.speechDefaultPending)
    }

    @Test func aCancelledAttemptSpendsNothing() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        shell.onRead = { withUnsafeCurrentTask { $0?.cancel() } }
        await Task { await apply(files) }.value
        #expect(shell.commands == [SpeechDefaultWrite.read])
        #expect(files.speechDefaultPending)
    }

    @Test func oneAttemptRunsAtATime() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        let writer = SpeechDefaultWriter()
        var held: CheckedContinuation<Void, Never>?
        shell.onRead = { await withCheckedContinuation { held = $0 } }
        let first = Task { await apply(files, writer) }
        let deadline = ContinuousClock.now + .seconds(5)
        while held == nil, ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        let release = try #require(held)
        shell.onRead = {}
        await apply(files, writer)
        #expect(shell.commands == [SpeechDefaultWrite.read])
        release.resume()
        await first.value
        #expect(shell.commands == asked)
    }
}
