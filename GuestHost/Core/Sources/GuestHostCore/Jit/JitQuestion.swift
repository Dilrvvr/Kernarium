// SPDX-License-Identifier: GPL-2.0-or-later

import Observation

/// One start's question. The first answer settles it and freezes the reason.
@MainActor
@Observable
public final class JitQuestion {
    public enum Reason: Equatable, Sendable {
        case noDebugger
        case failed
        case otherSettings
        case stillPreparing
        case unsupported
    }

    public enum Answer: CaseIterable, Equatable, Sendable {
        case jit
        case withoutJit
        case stop
    }

    public let shape: JitShape
    public private(set) var reason: Reason
    public var preparing: Bool { reason == .stillPreparing }
    /// A preparation that began while the question was visible uses the
    /// ordinary preparing state. This flag identifies the bound's notice.
    public private(set) var preparationExceededBound: Bool

    struct Resolution {
        let answer: Answer
        let reason: Reason
    }

    @ObservationIgnored private(set) var resolution: Resolution?
    @ObservationIgnored private var waiter: CheckedContinuation<Resolution, Never>?

    /// Builds the question at a particular preparation state.
    public init(shape: JitShape, reason: Reason, preparationExceededBound: Bool = false) {
        self.shape = shape
        self.reason = reason
        self.preparationExceededBound = reason == .stillPreparing && preparationExceededBound
    }

    public func answer(_ answer: Answer) {
        guard resolution == nil else { return }
        let result = Resolution(answer: answer, reason: reason)
        resolution = result
        waiter?.resume(returning: result)
        waiter = nil
    }

    func update(reason: Reason) {
        guard resolution == nil else { return }
        self.reason = reason
        preparationExceededBound = false
    }

    /// Called once by the coordinator. The UI may already have answered.
    func waitForAnswer() async -> Resolution {
        if let resolution { return resolution }
        return await withCheckedContinuation { waiter = $0 }
    }
}

/// How a start passed the JIT decision without using JIT.
public enum JitFallbackChoice: Equatable, Sendable {
    case none
    case stated
    case asked
    case remembered
}

/// The reason and console line fixed at the decision. The application
/// publishes the line when it hands off the start.
public struct JitStartFallback: Equatable, Sendable {
    public enum Reason: Equatable, Sendable {
        case unavailable(JitQuestion.Reason)
        case disabled
        case timedOut
    }

    public let reason: Reason
    let line: String?
}
