// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// Android's background playback hardening on a real guest. Runs alone with
/// ANDARIUM_AUDIO_HARDENING_TESTS=1 and ANDARIUM_GUEST_INSTANCE=audio-hardening, on a Mac
/// (Designed for iPad), an iPad or the Simulator, with an isolated guest. The application turns
/// the hardening off for every guest app at each Android boot (`AudioHardeningOff`); the test
/// needs no player: once the boot has completed, the guest's audio service says it holds the
/// override (`mHardeningOverride=1`, DISABLE), and still says so half a minute later. It reads
/// the guest through the shell the application uses and nothing of the application's own state,
/// so the same row on a build without the change reads 0 and fails.
///
/// The test prints the readings on AUDIO_HARDENING lines.
@MainActor
struct AudioHardeningGuestTests {
    private static let name = "audio-hardening"
    private static let read = "dumpsys audio | grep mHardeningOverride"

    private func reading(_ operations: AdbGuestOperations) async throws -> String {
        let result = try await operations.shell(Self.read, limit: .seconds(15))
        return result.text.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    @Test(.timeLimit(.minutes(25)))
    func theGuestsAudioHardeningIsOffOnceTheBootHasCompleted() async throws {
        guard ProcessInfo.processInfo.environment["ANDARIUM_AUDIO_HARDENING_TESTS"] == "1" else { return }
        try #require(ProcessInfo.processInfo.environment["ANDARIUM_GUEST_INSTANCE"] == Self.name)
        try await withAndroidGuest { _, operations in
            // The fixture returns once the guest reports its boot done; the application's command goes out as soon
            // as its shell answers, which may be a moment later.
            var said = try await reading(operations)
            print("AUDIO_HARDENING: at boot completion: \(said)")
            let deadline = ContinuousClock.now + .seconds(60)
            while said != "mHardeningOverride=1", ContinuousClock.now < deadline {
                try await Task.sleep(for: .seconds(2))
                said = try await reading(operations)
            }
            print("AUDIO_HARDENING: after the application's command: \(said)")
            #expect(said == "mHardeningOverride=1", "the guest's hardening is not off: \(said)")
            // It stays off: the override lives in Android's memory for the boot.
            try await Task.sleep(for: .seconds(30))
            let later = try await reading(operations)
            print("AUDIO_HARDENING: 30 s later: \(later)")
            #expect(later == "mHardeningOverride=1", "the override did not last: \(later)")
        }
    }

    /// The framework restarts without a new kernel: the watchdog kills system_server (the shell's `am hang` holds the
    /// activity manager until it does, which takes the watchdog's minutes), init restarts the zygote and Android
    /// completes its boot again, with its audio service built anew. The application asks again.
    @Test(.timeLimit(.minutes(25)))
    func theGuestsAudioHardeningIsOffAgainAfterTheFrameworkRestarts() async throws {
        guard ProcessInfo.processInfo.environment["ANDARIUM_AUDIO_HARDENING_TESTS"] == "1" else { return }
        try #require(ProcessInfo.processInfo.environment["ANDARIUM_GUEST_INSTANCE"] == Self.name)
        try await withAndroidGuest { _, operations in
            func pid() async -> String? {
                guard let result = try? await operations.shell("pidof system_server", limit: .seconds(15)),
                      result.exitCode == 0 else { return nil }
                return result.text.trimmingCharacters(in: .whitespacesAndNewlines)
            }
            var said = try await reading(operations)
            let first = ContinuousClock.now + .seconds(60)
            while said != "mHardeningOverride=1", ContinuousClock.now < first {
                try await Task.sleep(for: .seconds(2))
                said = try await reading(operations)
            }
            print("AUDIO_HARDENING: before the restart: \(said)")
            #expect(said == "mHardeningOverride=1")
            let before = try #require(await pid())
            // Ends when system_server is gone; the connection answers nothing until then.
            let hang = Task { try? await operations.shell("am hang --allow-restart", limit: .seconds(900)) }
            defer { hang.cancel() }
            var after = before
            let killed = ContinuousClock.now + .seconds(600)
            while after == before, ContinuousClock.now < killed {
                try await Task.sleep(for: .seconds(5))
                after = await pid() ?? before
            }
            print("AUDIO_HARDENING: system_server \(before) -> \(after)")
            try #require(after != before, "the watchdog did not restart system_server")
            // Android completes its boot again and the application asks again.
            var again = ""
            let back = ContinuousClock.now + .seconds(240)
            while again != "mHardeningOverride=1", ContinuousClock.now < back {
                try await Task.sleep(for: .seconds(3))
                again = (try? await reading(operations)) ?? ""
            }
            print("AUDIO_HARDENING: after the restart: \(again)")
            #expect(again == "mHardeningOverride=1", "the override was lost with the framework: \(again)")
        }
    }
}
