// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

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
