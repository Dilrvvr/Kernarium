// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// Gives a new guest its default speech engine (`SpeechDefaultWrite`), one
/// attempt at a time.
@MainActor
final class SpeechDefaultWriter {
    private var writing = false

    func apply(
        in instance: InstanceFiles, offered: Bool, passed: Bool,
        canAskGuest: @MainActor () -> Bool, shell: @MainActor (String, Duration) async throws -> ShellResult
    ) async {
        guard SpeechDefaultWrite.shouldRead(offered: offered, passed: passed, pending: instance.speechDefaultPending),
            !writing, canAskGuest()
        else { return }
        writing = true
        defer { writing = false }
        let limit: Duration = .seconds(5)
        // A shell that does not answer spends nothing.
        guard let current = try? await shell(SpeechDefaultWrite.read, limit), current.exitCode == 0,
            !Task.isCancelled, canAskGuest()
        else { return }
        // The marker goes before the write: a write that fails, or whose answer is lost, is not sent again.
        guard (try? instance.takeSpeechDefault()) != nil,
            SpeechDefaultWrite.settingIsUnset(current.text)
        else { return }
        _ = try? await shell(SpeechDefaultWrite.write, limit)
    }
}
