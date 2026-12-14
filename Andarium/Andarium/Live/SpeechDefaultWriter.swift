// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

@MainActor
final class SpeechDefaultWriter {
    private var writing = false

    /// `shell` runs its `beforeSend` once the guest is connected and before the
    /// command goes out, and sends nothing where that throws.
    func apply(
        in instance: InstanceFiles, offered: Bool, passed: Bool,
        canAskGuest: @escaping @MainActor @Sendable () -> Bool,
        shell:
            @MainActor (String, Duration, @escaping @MainActor @Sendable () throws -> Void) async throws
            -> ShellResult
    ) async {
        guard SpeechDefaultWrite.shouldSend(offered: offered, passed: passed, pending: instance.speechDefaultPending),
            !writing, canAskGuest()
        else { return }
        writing = true
        defer { writing = false }
        // The marker is taken as the command goes out: a guest is sent it once,
        // whatever comes of it, and one it never reached is still owed. Connecting
        // takes time, so whether it may be asked is put again at that point.
        _ = try? await shell(SpeechDefaultWrite.command, .seconds(30)) {
            guard canAskGuest() else { throw CancellationError() }
            try instance.takeSpeechDefault()
        }
    }
}
