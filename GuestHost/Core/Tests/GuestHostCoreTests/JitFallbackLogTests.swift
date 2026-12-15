// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import Testing

struct JitFallbackLogTests {
    /// Full console lines read by the benchmark tooling, with the original
    /// byte spelling for each application. A ready start has no fallback.
    @Test(arguments: [
        ("Andarium", "gadget", [
            "Andarium: Started without JIT: the launch keeps the gadget engine.",
            "Andarium: Started without JIT: StikDebug is not connected.",
            "Andarium: Started without JIT: StikDebug could not prepare it.",
            "Andarium: Started without JIT: the CPU or memory changed after StikDebug prepared it. Open Andarium from StikDebug again.",
            "Andarium: Started without JIT: this copy of Andarium cannot use it.",
            "Andarium: Started without JIT: StikDebug had not finished preparing it.",
        ]),
        ("Deckarium", "interpreter", [
            "Deckarium: Started without JIT: the launch keeps the interpreter engine.",
            "Deckarium: Started without JIT: StikDebug is not connected.",
            "Deckarium: Started without JIT: StikDebug could not prepare it.",
            "Deckarium: Started without JIT: the CPU or memory changed after StikDebug prepared it. Open Deckarium from StikDebug again.",
            "Deckarium: Started without JIT: this copy of Deckarium cannot use it.",
            "Deckarium: Started without JIT: StikDebug had not finished preparing it.",
        ]),
    ])
    func consoleLines(application: String, engine: String, expected: [String]) {
        #expect(JitAnswer.ready.fallbackLog(application: application, engine: engine) == nil)
        let answers: [JitAnswer] = [.disabled, .noDebugger, .failed, .otherSettings, .unsupported]
        let sentences = answers.map { $0.fallbackLog(application: application, engine: engine) }
            + [JitAnswer.preparationTimedOutLog]
        let actual = sentences.map { sentence in
            sentence.map { Array(JitCoordinator.consoleLine(prefix: application, $0).utf8) }
        }
        #expect(actual == expected.map { Optional(Array($0.utf8)) })
    }
}
