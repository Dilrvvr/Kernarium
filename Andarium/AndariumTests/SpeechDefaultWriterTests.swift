// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import os
import Testing
@testable import Andarium

/// The one command that gives a new guest its default speech engine
/// (`SpeechDefaultWriter`), with a closure's stand-in for the guest's shell.
@MainActor
struct SpeechDefaultWriterTests {
    private struct Lost: Error {}

    /// The guest's shell: what it was sent, and what comes of it.
    @MainActor
    private final class FakeShell {
        var commands: [String] = []
        /// Where the guest is not reached, nothing is sent and `beforeSend` does not run.
        var reached = true
        /// The answer of what was sent never comes.
        var lost = false
        /// Whether the guest may be asked, for a test that changes it between the asking and the sending.
        var askable = true
        var beforeSending: @MainActor () async -> Void = {}
        var onSent: @MainActor () -> Void = {}

        func run(
            _ command: String, _: Duration, _ beforeSend: @escaping @MainActor @Sendable () throws -> Void
        ) async throws -> ShellResult {
            await beforeSending()
            guard reached else { throw Lost() }
            try beforeSend()
            commands.append(command)
            onSent()
            if lost { throw Lost() }
            return ShellResult(stdout: Data(), exitCode: 0)
        }
    }

    private let shell = FakeShell()
    private let sent = [SpeechDefaultWrite.command]

    /// An instance's directory: of a guest set up with its marker, or of one an earlier version set up.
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
        offered: Bool = true, passed: Bool = true,
        canAskGuest: @escaping @MainActor @Sendable () -> Bool = { true }
    ) async {
        await (writer ?? SpeechDefaultWriter()).apply(
            in: files, offered: offered, passed: passed, canAskGuest: canAskGuest, shell: shell.run)
    }

    @Test func aNewGuestIsSentItsDefaultOnce() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        let writer = SpeechDefaultWriter()
        await apply(files, writer)
        #expect(shell.commands == sent)
        #expect(!files.speechDefaultPending)
        await apply(files, writer)
        await apply(files)
        #expect(shell.commands == sent)
    }

    @Test func aGuestAnEarlierVersionSetUpIsNeverSentOne() async throws {
        let files = try instance(new: false)
        defer { try? FileManager.default.removeItem(at: files.directory) }
        await apply(files)
        #expect(shell.commands.isEmpty)
    }

    @Test func theMarkerIsGoneWhenTheCommandGoesOut() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        var pendingAsSent: [Bool] = []
        shell.onSent = { pendingAsSent.append(files.speechDefaultPending) }
        await apply(files)
        #expect(pendingAsSent == [false])
    }

    @Test func aMarkerThatCannotBeRemovedMeansNothingIsSent() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        try FileManager.default.setAttributes([.posixPermissions: 0o500], ofItemAtPath: files.directory.path)
        defer { try? FileManager.default.setAttributes([.posixPermissions: 0o700], ofItemAtPath: files.directory.path) }
        await apply(files)
        #expect(shell.commands.isEmpty)
        #expect(files.speechDefaultPending)
    }

    @Test func aCommandWhoseAnswerIsLostIsNotSentAgain() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        shell.lost = true
        await apply(files)
        #expect(shell.commands == sent)
        #expect(!files.speechDefaultPending)
        shell.lost = false
        await apply(files)
        #expect(shell.commands == sent)
    }

    @Test func aGuestThatIsNotReachedIsStillOwed() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        shell.reached = false
        await apply(files)
        #expect(shell.commands.isEmpty)
        #expect(files.speechDefaultPending)
        shell.reached = true
        await apply(files)
        #expect(shell.commands == sent)
    }

    @Test func nothingIsSentUntilSpeechIsOfferedAndItsCheckPassed() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        await apply(files, offered: false)
        await apply(files, passed: false)
        #expect(shell.commands.isEmpty)
        #expect(files.speechDefaultPending)
        // A later start of the same guest, the check passed.
        await apply(files)
        #expect(shell.commands == sent)
    }

    @Test func theGuestSetUpAfterAnEraseIsSentItsOwn() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        await apply(files)
        try files.removeAll()
        try Data().write(to: files.speechDefault)
        await apply(files)
        #expect(shell.commands == sent + sent)
    }

    @Test func aGuestThatCannotBeAskedIsNotSentOne() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        await apply(files, canAskGuest: { false })
        #expect(shell.commands.isEmpty)
        #expect(files.speechDefaultPending)
    }

    @Test func aGuestThatMayNoLongerBeAskedWhenReachedKeepsItsMarker() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        shell.beforeSending = { [shell] in shell.askable = false }
        await apply(files, canAskGuest: { [shell] in shell.askable })
        #expect(shell.commands.isEmpty)
        #expect(files.speechDefaultPending)
    }

    @Test func oneAttemptRunsAtATime() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        let writer = SpeechDefaultWriter()
        var held: CheckedContinuation<Void, Never>?
        var reachings = 0
        shell.beforeSending = {
            reachings += 1
            if reachings == 1 { await withCheckedContinuation { held = $0 } }
        }
        let first = Task { await apply(files, writer) }
        let deadline = ContinuousClock.now + .seconds(5)
        while held == nil, ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        let release = try #require(held)
        await apply(files, writer)
        #expect(reachings == 1)
        release.resume()
        await first.value
        #expect(shell.commands == sent)
    }

    // MARK: Over adb

    /// A guest that is not there to connect to.
    private nonisolated struct NoGuest: AdbConnector {
        func connect() throws -> any AdbTransport { throw AdbError.guestGone }
    }

    private func operations(_ connector: any AdbConnector) throws -> AdbGuestOperations {
        AdbGuestOperations(
            identity: try throwawayIdentity(), clock: GuestRunClock(), device: "iPad", connector: connector,
            hostFree: { .max }, run: GuestRunMark.random())
    }

    /// The writer over the app's own shell, `atSend` running as the command is about to go out.
    private func send(
        _ files: InstanceFiles, over operations: AdbGuestOperations, atSend: @escaping @Sendable () -> Void = {}
    ) async {
        await SpeechDefaultWriter().apply(
            in: files, offered: true, passed: true, canAskGuest: { true },
            shell: { command, limit, beforeSend in
                try await operations.shell(command, limit: limit) {
                    atSend()
                    try beforeSend()
                }
            })
    }

    @Test func theDefaultGoesToAndroidInOneCommandOnOneConnection() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let alreadyThere = OSAllocatedUnfairLock(initialState: [[String]]())
        await send(files, over: try operations(adbd)) { alreadyThere.withLock { $0.append(adbd.shellCommands) } }
        // Asked once, with nothing of the writer's at the guest before it.
        #expect(alreadyThere.withLock { $0 } == [[]])
        #expect(adbd.shellCommands == sent)
        #expect(adbd.connectionCount == 1)
        #expect(!files.speechDefaultPending)
    }

    @Test func aCommandThatMayNotGoOutNeverReachesAndroid() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let operations = try operations(adbd)
        await #expect(throws: (any Error).self) {
            _ = try await operations.shell(SpeechDefaultWrite.command) { throw CocoaError(.fileWriteNoPermission) }
        }
        #expect(adbd.shellCommands.isEmpty)
    }

    @Test func aCancelWhileConnectingKeepsTheMarker() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        let guest = GatedAdbd()
        defer { guest.shutdown() }
        guest.holdNext()
        let operations = try operations(guest)
        let attempt = Task { await send(files, over: operations) }
        let deadline = ContinuousClock.now + .seconds(5)
        while !guest.isHeld, ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        try #require(guest.isHeld)
        attempt.cancel()
        guest.release()
        await attempt.value
        #expect(files.speechDefaultPending)
        #expect(guest.adbd.shellCommands.isEmpty)
    }

    @Test func anAndroidThatIsNotReachedIsStillOwedItsDefault() async throws {
        let files = try instance()
        defer { try? FileManager.default.removeItem(at: files.directory) }
        await send(files, over: try operations(NoGuest()))
        #expect(files.speechDefaultPending)
    }
}
