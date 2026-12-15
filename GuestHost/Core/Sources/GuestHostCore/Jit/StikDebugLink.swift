// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// How an application reaches StikDebug for Home's "Turn on JIT": whether it
/// can be opened, opening it with the call (`StikDebugRequest`), and the two
/// facts the call names about this process. The application gives the
/// system's (`StikDebugLink.live`); a test gives its own, so that nothing
/// opens another application.
public struct StikDebugLink {
    /// StikDebug is installed and can be opened (`canOpenURL`).
    public var canOpen: @MainActor () -> Bool
    /// Opens the call; false when the system did not open it.
    public var open: @MainActor (URL) async -> Bool
    /// The bundle identifier StikDebug returns to, read when the call is made.
    public var bundleIdentifier: @MainActor () -> String?
    public var processIdentifier: @MainActor () -> Int32

    public init(
        canOpen: @escaping @MainActor () -> Bool,
        open: @escaping @MainActor (URL) async -> Bool,
        bundleIdentifier: @escaping @MainActor () -> String?,
        processIdentifier: @escaping @MainActor () -> Int32
    ) {
        self.canOpen = canOpen
        self.open = open
        self.bundleIdentifier = bundleIdentifier
        self.processIdentifier = processIdentifier
    }
}

/// What the runtime side of the JIT gives an application: whether a debugger
/// that serves the request is attached, whether the memory prepared for this
/// process holds a guest of a shape, and the preparation itself.
@MainActor
public protocol JitDriver: AnyObject {
    /// Whether a debugger that serves the JIT is attached to the application
    /// now.
    func jitDebuggerAttached() -> Bool
    /// Whether the executable memory prepared for this process holds a guest
    /// of `shape`, so that a start of it runs on the JIT. It asks no debugger
    /// and never blocks.
    func jitMemoryFits(_ shape: JitShape) -> Bool
    /// Prepares the JIT's executable memory for `shape` when `wanted`, or
    /// tells an attached debugger to leave when not, and says how it came
    /// out. It takes the seconds the debugger takes and never blocks the main
    /// thread. Without a servicing debugger it asks the runtime nothing.
    func prepareJit(wanted: Bool, shape: JitShape) async -> JitAnswer
}

/// Whether a debugger that is attached is one that serves the JIT's request,
/// which the runtime makes with a breakpoint that stops every thread of the
/// process until the debugger answers it. An application names the setting of
/// its launch that decides it.
public struct JitDebuggerGate: Sendable {
    public let setting: String

    public init(setting: String) {
        self.setting = setting
    }

    /// A Release build is run from StikDebug, whose script serves the request,
    /// so it asks unless the launch says "0": a developer who runs a Release
    /// build under Xcode sets it to 0, because lldb would stop at the
    /// breakpoint and never serve it. A Debug build is run under Xcode, so it
    /// asks only when the launch says "1" (the test harness's stand-in
    /// debugger does).
    public func serves(in environment: [String: String], debugBuild: Bool) -> Bool {
        let value = environment[setting]
        return debugBuild ? value == "1" : value != "0"
    }

    /// The way Home reaches StikDebug in a build: `link` where an attached
    /// debugger counts as serving, and none where it never would (a Debug
    /// build the launch does not say serves). A call made there could only
    /// wait out its deadline, so Home does not offer it.
    public func offering(
        _ link: StikDebugLink, in environment: [String: String], debugBuild: Bool
    ) -> StikDebugLink? {
        serves(in: environment, debugBuild: debugBuild) ? link : nil
    }
}
