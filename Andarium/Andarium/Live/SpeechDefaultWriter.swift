// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// One write attempt at a time. The marker follows the data disk's identity
/// so the setting can be considered again after the instance is erased.
@MainActor
final class SpeechDefaultWriter {
    private var writing = false
    private var wrote: URL?

    func reset() { wrote = nil }

    func apply(
        in instance: URL, offered: Bool, passed: Bool, enabled: Bool = SpeechDefaultWrite.enabled,
        canAskGuest: @MainActor () -> Bool, shell: @MainActor (String, Duration) async throws -> ShellResult
    ) async {
        let marker = instance.appendingPathComponent(InstanceFiles.identityFile + ".speech-default")
        guard SpeechDefaultWrite.shouldRead(
            offered: offered, passed: passed, alreadyWrote: wrote == marker
                || FileManager.default.fileExists(atPath: marker.path), enabled: enabled),
            !writing, canAskGuest()
        else { return }
        writing = true
        defer { writing = false }
        let limit: Duration = .seconds(5)
        guard let current = try? await shell(SpeechDefaultWrite.read, limit),
              current.exitCode == 0, SpeechDefaultWrite.settingIsUnset(current.text),
              !Task.isCancelled, canAskGuest(),
              let result = try? await shell(SpeechDefaultWrite.write, limit), result.exitCode == 0
        else { return }
        wrote = marker
        try? Data().write(to: marker, options: .atomic)
    }
}
