// SPDX-License-Identifier: GPL-2.0-or-later

extension JitAnswer {
    /// The line a start that required the JIT and ran without it logs, in
    /// English, for the benchmark tooling that reads it; nil for an answer
    /// that is no such fall-back.
    public func fallbackLog(application: String, engine: String) -> String? {
        switch self {
        case .ready: nil
        case .disabled: "Started without JIT: the launch keeps the \(engine) engine."
        case .noDebugger: "Started without JIT: StikDebug is not connected."
        case .failed: Self.preparationFailedLog
        case .otherSettings:
            "Started without JIT: the CPU or memory changed after StikDebug prepared it. Open \(application) from StikDebug again."
        case .unsupported: "Started without JIT: this copy of \(application) cannot use it."
        }
    }

    private static let preparationFailedLog = "Started without JIT: StikDebug could not prepare it."

    /// A start that goes on while preparation is still running.
    public static let preparationTimedOutLog = "Started without JIT: StikDebug had not finished preparing it."
}

extension JitStartFallback.Reason {
    func log(application: String, engine: String, choice: JitFallbackChoice) -> String? {
        let answer: JitAnswer
        switch self {
        case .unavailable(.stillPreparing):
            return JitAnswer.preparationTimedOutLog + choice.logSuffix
        case .unavailable(.failed): answer = .failed
        case .unavailable(.unsupported): answer = .unsupported
        case .unavailable(.otherSettings): answer = .otherSettings
        case .unavailable(.noDebugger), .timedOut: answer = .noDebugger
        case .disabled: answer = .disabled
        }
        return answer.fallbackLog(application: application, engine: engine).map { $0 + choice.logSuffix }
    }
}

extension JitFallbackChoice {
    fileprivate var logSuffix: String {
        switch self {
        case .asked: " (asked)"
        case .remembered: " (remembered)"
        case .none, .stated: ""
        }
    }
}
