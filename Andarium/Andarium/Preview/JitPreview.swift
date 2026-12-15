// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

extension AppModel {
    /// Plays one of the JIT's states, as the preview has no runtime to reach
    /// it: the process's status is set to where that state is read from.
    /// `stikDebugOpenable` plays a device that has StikDebug, where Home offers
    /// "Turn on JIT" in the states that mend by it.
    func playJit(_ state: JitStatus.State, stikDebugOpenable: Bool = false) {
        let shape = JitShape(memoryMiB: guest?.memoryMiB ?? 4096, processorCount: guest?.cores ?? 4)
        jit.debuggerAttached = false
        jit.call = .none
        self.stikDebugOpenable = stikDebugOpenable
        previewJitFits = true
        switch state {
        case .off: jit.region = .unprepared
        case .waiting:
            jit.region = .unprepared
            jit.call = .waiting(until: .greatestFiniteMagnitude)
        case .timedOut:
            jit.region = .unprepared
            jit.call = .timedOut
        case .preparing: jit.region = .preparing(shape)
        case .active: jit.region = .prepared
        case .needsReopen:
            jit.region = .prepared
            previewJitFits = false
        case .failed: jit.region = .failed
        }
    }
}

extension AppModel {
    /// Plays the runtime's part of a start by a person who turned JIT on
    /// (`-jitStart <name>`): the status stands where a start of that kind
    /// finds it, and the boot screen runs the coordinator's own decision
    /// before its steps play. The names: `no-debugger`, `failed`,
    /// `other-settings`, `preparing` (a preparation under way that does not
    /// finish), `prepares` (one that finishes while the question shows) and
    /// `unsupported`, which a runtime's answer sets and the preview presents
    /// as it is.
    func playJitStart(_ name: String) {
        let shape = JitShape(memoryMiB: guest?.memoryMiB ?? 4096, processorCount: guest?.cores ?? 4)
        // A serving debugger was read once: the launch has JIT intent.
        jit.debuggerAttached = true
        jit.debuggerAttached = false
        jit.call = .none
        previewJitFits = true
        switch name {
        case "failed": jit.region = .failed
        case "other-settings":
            jit.region = .prepared
            previewJitFits = false
        case "preparing", "prepares": jit.region = .preparing(shape)
        default: jit.region = .unprepared
        }
        previewBootGate = { [weak self] _ in
            guard let self else { return false }
            if name == "unsupported" {
                self.jitQuestion = JitQuestion(shape: shape, reason: .unsupported)
                while self.jitQuestion != nil, !Task.isCancelled {
                    try? await Task.sleep(for: .milliseconds(50))
                }
            } else {
                _ = await self.decideStartOnJit(shape, isCurrent: { true }) { [weak self] question in
                    self?.jitQuestion = question
                    guard name == "prepares" else { return }
                    // The preparation ends while the question shows: the coordinator
                    // answers it as the runtime's answer would.
                    Task { @MainActor [weak self] in
                        try? await Task.sleep(for: .seconds(4))
                        self?.jit.region = .prepared
                        question.answer(.jit)
                    }
                }
                self.jitQuestion = nil
            }
            guard case .booting = self.phase else { return false }
            return true
        }
    }

    /// Plays Home's wait for StikDebug ending as a timeout after `seconds`
    /// (`-jitWaitEnds`): Start is held while it waits and free after.
    func playJitWaitEnds(after seconds: Int) {
        Task { @MainActor [weak self] in
            try? await Task.sleep(for: .seconds(seconds))
            guard let self, case .waiting = self.jit.call else { return }
            self.jit.call = .timedOut
        }
    }
}
