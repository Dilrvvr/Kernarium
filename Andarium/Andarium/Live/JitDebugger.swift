// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_JIT

import AndariumCore
import Foundation
import GuestHostCore

/// The debugger side of the JIT: whether one is attached to Andarium and
/// serves the runtime's request for executable memory, and the preparation
/// the runtime makes with it.
nonisolated struct JitDebugger: Sendable {
    /// The setting that says whether an attached debugger is one that serves
    /// the request.
    static let servesSetting = "ANDARIUM_JIT_DEBUGGER"

    /// The launch's environment, which the gate reads.
    private let environment: [String: String]

    init(environment: [String: String] = ProcessInfo.processInfo.environment) {
        self.environment = environment
    }

    /// Whether an attached debugger is one that serves the request, which the
    /// runtime makes with a breakpoint that stops every thread of the process
    /// until the debugger answers it. A Release build is run from StikDebug,
    /// whose script serves it, so it asks unless the launch says "0": a
    /// developer who runs a Release build under Xcode sets it to 0, because
    /// lldb would stop at the breakpoint and never serve it. A Debug build is
    /// run under Xcode, so it asks only when the launch says "1" (the test
    /// harness's stand-in debugger does).
    static func serves(in environment: [String: String], debugBuild: Bool) -> Bool {
        JitDebuggerGate(setting: servesSetting).serves(in: environment, debugBuild: debugBuild)
    }

    var serves: Bool {
        #if DEBUG
        Self.serves(in: environment, debugBuild: true)
        #else
        Self.serves(in: environment, debugBuild: false)
        #endif
    }

    /// The way Home reaches StikDebug in this build: `link` where an attached
    /// debugger counts as serving, none where it never would, so that the
    /// call is not offered where it could only time out.
    static func offering(
        _ link: StikDebugLink, in environment: [String: String], debugBuild: Bool
    ) -> StikDebugLink? {
        JitDebuggerGate(setting: servesSetting).offering(link, in: environment, debugBuild: debugBuild)
    }

    func offering(_ link: StikDebugLink) -> StikDebugLink? {
        #if DEBUG
        Self.offering(link, in: environment, debugBuild: true)
        #else
        Self.offering(link, in: environment, debugBuild: false)
        #endif
    }

    /// A servicing debugger is attached now.
    func attached() -> Bool {
        serves && kernarium_runtime_loader_debugger_attached() != 0
    }

    /// The memory prepared for this process holds a guest of `shape`: a start
    /// of it finds the JIT ready. Nothing is asked of a debugger, and without
    /// a runtime loaded the answer is no.
    func memoryFits(_ shape: JitShape) -> Bool {
        kernarium_runtime_loader_jit_matches_prepared(
            UInt32(clamping: shape.memoryMiB), UInt32(clamping: shape.processorCount)) != 0
    }

    /// Prepares the executable memory for `shape` when `wanted`, or tells an
    /// attached debugger to leave when not, and says how it came out. The
    /// debugger takes seconds, so this runs off the main thread. Without a
    /// servicing debugger nothing is asked of the runtime: a request would
    /// stop in a debugger that does not serve it.
    func prepare(wanted: Bool, shape: JitShape, flavor: UInt32) async -> JitAnswer {
        let attached = attached()
        // Not wanted and nobody to tell to leave: nothing to do.
        guard wanted || attached else { return .disabled }
        // Wanted, but a debugger that does not serve the request may be
        // attached (Debug under Xcode): the runtime must not ask it.
        if wanted, !serves { return .noDebugger }
        return await Task.detached(priority: .userInitiated) { () -> JitAnswer in
            guard kernarium_runtime_loader_select(flavor) == 0 else { return .unsupported }
            return JitAnswer(runtimeValue: kernarium_runtime_loader_prepare_jit(
                wanted ? 1 : 0, UInt32(shape.memoryMiB), UInt32(shape.processorCount)))
        }.value
    }
}

#endif
