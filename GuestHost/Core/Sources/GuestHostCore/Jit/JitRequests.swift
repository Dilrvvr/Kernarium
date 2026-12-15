// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

// What an application asks of the debugger that serves the x86-64 or arm64 JIT's
// executable memory, what the runtime answers, and what the call to StikDebug
// is. The words, rows and cards are each application's own.

/// The guest memory and vCPU count the JIT's executable memory is prepared
/// for. The runtime prepares it once per process, for the guest at the time,
/// so a guest that no longer fits it waits for the next process.
public struct JitShape: Equatable, Sendable {
    public var memoryMiB: Int
    public var processorCount: Int

    public init(memoryMiB: Int, processorCount: Int) {
        self.memoryMiB = memoryMiB
        self.processorCount = processorCount
    }
}

/// What an application asks of a debugger that is attached.
public enum JitRequest: Equatable, Sendable {
    /// Prepare the executable memory for this guest.
    case prepare(JitShape)
    /// The launch keeps the interpreting engine: tell the debugger to go, so
    /// the guest never runs under it.
    case detach

    public var wantsJit: Bool {
        if case .prepare = self { true } else { false }
    }
}

/// What "Turn on JIT" asks of StikDebug, and how long it waits for it: the one
/// URL StikDebug takes to attach to a process that is already running and
/// serve its script, and the bounds of the wait. Nothing else is sent.
public enum StikDebugRequest {
    /// The scheme the application declares in `LSApplicationQueriesSchemes`,
    /// which `canOpenURL` needs to say whether StikDebug is installed.
    public static let scheme = "stikdebug"
    /// What `canOpenURL` is asked.
    public static let probe = URL(string: "\(scheme)://")!
    /// The script StikDebug runs for the request: its bundled one that serves
    /// the application's request for executable memory.
    public static let script = "universal.js"
    /// The wait for a debugger to attach after the call, in seconds.
    public static let waitLimit: TimeInterval = 90
    /// How often the wait reads whether a debugger is attached.
    public static let pollInterval = Duration.milliseconds(500)

    /// The call for the process `processIdentifier` of the application
    /// `bundleIdentifier`, which is read at run time: a sideloading tool signs
    /// a copy under another identifier. StikDebug brings the application back
    /// to the front by itself once it has the identifier.
    public static func url(bundleIdentifier: String, processIdentifier: Int32) -> URL? {
        let unreserved = CharacterSet.alphanumerics.union(CharacterSet(charactersIn: "-._~"))
        guard let identifier = bundleIdentifier.addingPercentEncoding(withAllowedCharacters: unreserved),
            !identifier.isEmpty
        else { return nil }
        return URL(
            string: "\(scheme)://enable-jit?bundle-id=\(identifier)&pid=\(processIdentifier)&script-name=\(script)")
    }
}

/// Where Home's call to StikDebug stands, which the status keeps beside the
/// process's own state (`JitStatus.call`).
public enum StikDebugCall: Equatable, Sendable {
    /// No call, or one that ended with the debugger attached or with a start.
    case none
    /// Called at some reading of the wait's clock: waits for a debugger until
    /// the deadline, in seconds of that clock.
    case waiting(until: TimeInterval)
    /// The call got no debugger in time, or could not be made.
    case timedOut
}

/// What one look of the wait found (`JitStatus.waited`).
public enum StikDebugWait: Equatable, Sendable {
    /// Nothing is attached yet; look again.
    case keepWaiting
    /// A debugger is attached: the existing preparation takes over.
    case debuggerAttached
    /// The wait is over: the deadline passed, or it may not go on.
    case over
}

/// What the runtime answered when asked to prepare the JIT
/// (`kernarium_runtime_prepare_jit`).
public enum JitAnswer: Equatable, Sendable {
    /// The executable memory is prepared; the start runs on the JIT.
    case ready
    /// This build cannot make executable memory.
    case unsupported
    /// No debugger is attached to the application.
    case noDebugger
    /// The debugger did not prepare the memory, or the memory did not run code.
    case failed
    /// The memory is prepared for another guest memory or vCPU count.
    case otherSettings
    /// The launch keeps the interpreting engine; an attached debugger was told
    /// to leave.
    case disabled

    /// The answer for a `KERNARIUM_RUNTIME_JIT_` value; one this version does
    /// not know is a failure.
    public init(runtimeValue: Int32) {
        switch runtimeValue {
        case 0: self = .ready
        case 1: self = .unsupported
        case 2: self = .noDebugger
        case 4: self = .otherSettings
        case 5: self = .disabled
        default: self = .failed
        }
    }
}

/// Where the process stands with the JIT's executable memory, which it can
/// prepare once.
public enum JitRegion: Equatable, Sendable {
    /// Nothing is prepared, and a debugger that is attached now can prepare it.
    case unprepared
    /// The request is under way, for this guest.
    case preparing(JitShape)
    /// The memory is prepared. Whether the guest fits it is read each time
    /// (`JitStatus.memoryFitsGuest`); the debugger has left, and the memory
    /// stays prepared and wired until the process ends.
    case prepared
    /// The debugger did not prepare the memory, or what it prepared did not
    /// run code: the process makes no other attempt.
    case failed
}

/// What a launch says about the JIT engine, resolved by each application from
/// the settings it reads. A person's launch states nothing: the JIT follows
/// the debugger they attached. A launch that automation measures states its
/// engine, so that a run keeps the engine its harness chose whatever is
/// attached.
public struct JitLaunchPolicy: Equatable, Sendable {
    /// The interpreting engine, whatever is attached; an attached debugger is
    /// told to leave, and every start states the engine to the runtime.
    public var keepsGadgets: Bool
    /// The JIT is required: the run says so when it started without it.
    public var requiresJit: Bool

    public init(keepsGadgets: Bool, requiresJit: Bool) {
        self.keepsGadgets = keepsGadgets
        self.requiresJit = requiresJit
    }

    /// The JIT is prepared when a compatible debugger is attached.
    public static let automatic = JitLaunchPolicy(keepsGadgets: false, requiresJit: false)
    public static let forceGadgets = JitLaunchPolicy(keepsGadgets: true, requiresJit: false)
    public static let requireJit = JitLaunchPolicy(keepsGadgets: false, requiresJit: true)
    /// The JIT was required and the engine setting asks for the interpreting
    /// engine: it runs, and the start logs why it ran without the JIT.
    public static let requireJitBeatenByGadgets = JitLaunchPolicy(keepsGadgets: true, requiresJit: true)
}
