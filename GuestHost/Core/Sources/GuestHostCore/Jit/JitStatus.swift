// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What an application says about the JIT, as one value: what the build and
/// the launch allow, what the process has done about the executable memory,
/// and what is read now (a debugger attached, the guest, whether it fits the
/// memory). The JIT turns on by itself when a compatible debugger answers;
/// intent lasts for the running process once a serving debugger is read or
/// preparation begins. Calling StikDebug from Home (`call`) waits for a
/// debugger to attach.
///
/// The model feeds it only through `read`, `began`, `ended` and the steps of
/// the call (`askStikDebug`, `stikDebugDidNotOpen`, `waited`, `endedWait`), so
/// every transition is a pure function of its inputs.
public struct JitStatus: Equatable, Sendable {
    /// What Home shows.
    public enum State: Equatable, Sendable {
        /// The next start runs on the interpreting engine: nothing is attached
        /// that has prepared the JIT, or the launch keeps that engine.
        case off
        /// A debugger is preparing the JIT, or is attached and about to.
        case preparing
        /// The memory is prepared for this guest: the next start uses the JIT.
        case active
        /// The memory is prepared for another guest memory or vCPU count: the
        /// next start runs without the JIT until the application is opened
        /// again.
        case needsReopen
        /// The debugger did not prepare the memory: no JIT for the rest of
        /// this process.
        case failed
        /// Home called StikDebug and waits for it to attach.
        case waiting
        /// Like `off`, after a call that got no debugger in time: the next
        /// start runs without the JIT, and Home may call again.
        case timedOut
    }

    /// This build on this device can run the guest on the JIT engine at all.
    public var available: Bool
    /// What the launch says about the engine.
    public var policy: JitLaunchPolicy
    /// Where the process stands with the executable memory.
    public var region = JitRegion.unprepared
    /// Where Home's call to StikDebug stands. It shows only while nothing is
    /// attached and no memory is prepared or being prepared: a debugger that
    /// attaches ends it (`waited`, `began`).
    public var call = StikDebugCall.none
    /// This automatic launch has seen a serving debugger or begun preparation.
    public private(set) var hasJitIntent = false
    /// A debugger that serves the request is attached now. One that leaves
    /// ends the attachment the detach request was made for, so the next one
    /// is told to leave too.
    public var debuggerAttached = false {
        didSet {
            if debuggerAttached {
                noteJitIntent()
            } else {
                detachAsked = false
                detachRearmed = false
            }
        }
    }
    /// The guest as it is now.
    public var guest: JitShape?
    /// The prepared memory holds what the guest needs
    /// (`kernarium_runtime_loader_jit_matches_prepared`).
    public var memoryFitsGuest = false
    /// The debugger attached now was already told to leave, for a launch that
    /// keeps the interpreting engine.
    public private(set) var detachAsked = false
    /// The answer to the detach request already made the next attachment
    /// eligible for another (`ended`).
    private var detachRearmed = false

    public init(available: Bool, policy: JitLaunchPolicy = .automatic) {
        self.available = available
        self.policy = policy
    }

    private mutating func noteJitIntent() {
        if available, policy == .automatic { hasJitIntent = true }
    }

    /// What Home shows.
    public var state: State {
        guard available, !policy.keepsGadgets else { return .off }
        switch region {
        case .preparing: return .preparing
        case .failed: return .failed
        case .prepared: return memoryFitsGuest ? .active : .needsReopen
        case .unprepared:
            if debuggerAttached { return .preparing }
            switch call {
            case .none: return .off
            case .waiting: return .waiting
            case .timedOut: return .timedOut
            }
        }
    }

    /// The next start boots on the JIT: the memory is prepared for the guest
    /// and the launch does not keep the interpreting engine.
    public var nextStartUsesJit: Bool {
        available && !policy.keepsGadgets && region == .prepared && memoryFitsGuest
    }

    /// Takes in what is read now: whether a compatible debugger is attached,
    /// the guest, and whether the prepared memory holds it.
    public mutating func read(debuggerAttached: Bool, guest: JitShape?, memoryFitsGuest: Bool) {
        self.debuggerAttached = debuggerAttached
        self.guest = guest
        self.memoryFitsGuest = memoryFitsGuest
    }

    /// What to ask of the attached debugger for a guest of `shape`, or nil for
    /// nothing. A debugger that is not attached is asked nothing, so that no
    /// request stops in one that does not serve it; memory that is prepared,
    /// being prepared or given up on is not asked for again; and a launch
    /// that keeps the interpreting engine tells a debugger to leave once.
    public func request(for shape: JitShape) -> JitRequest? {
        guard available, debuggerAttached else { return nil }
        if policy.keepsGadgets { return detachAsked ? nil : .detach }
        return region == .unprepared ? .prepare(shape) : nil
    }

    /// The request goes out.
    public mutating func began(_ request: JitRequest) {
        switch request {
        case .prepare(let shape):
            noteJitIntent()
            region = .preparing(shape)
            call = .none
        case .detach: detachAsked = true
        }
    }

    /// The runtime answered the request. A debugger that left before it
    /// served the request leaves the memory unprepared, so a later attempt
    /// may still prepare it; a debugger that did not prepare it, or memory
    /// that did not run code, is the process's one failure.
    public mutating func ended(_ request: JitRequest, with answer: JitAnswer) {
        // A debugger that was told to leave has left when the answer comes, so
        // the next one that is attached is another attachment, even when no
        // read saw the first one go. Once: a debugger that stays beyond the
        // answer is not asked again until a read has seen it gone.
        if case .detach = request, !detachRearmed {
            detachRearmed = true
            detachAsked = false
        }
        guard case .prepare = request else { return }
        switch answer {
        case .ready, .otherSettings: region = .prepared
        case .noDebugger, .disabled: region = .unprepared
        case .failed, .unsupported: region = .failed
        }
    }

    // MARK: Home's call to StikDebug

    /// Home offers "Turn on JIT": a device that has the JIT, a launch that
    /// does not keep the interpreting engine, StikDebug that can be opened,
    /// Home showing with no guest running, and the state Off (or Off after a
    /// call that timed out). Not while a debugger is attached or preparing,
    /// nor when the memory is prepared, needs a new process or failed: none of
    /// those is mended by another call.
    public func offersTurnOn(stikDebugOpenable: Bool, homeShowing: Bool) -> Bool {
        guard available, !policy.keepsGadgets, stikDebugOpenable, homeShowing else { return false }
        return state == .off || state == .timedOut
    }

    /// The person asked: the status waits for a debugger until `limit` seconds
    /// after `now`. Nothing changes where the call is not offered.
    @discardableResult
    public mutating func askStikDebug(
        at now: TimeInterval, stikDebugOpenable: Bool, homeShowing: Bool,
        limit: TimeInterval = StikDebugRequest.waitLimit
    ) -> Bool {
        guard offersTurnOn(stikDebugOpenable: stikDebugOpenable, homeShowing: homeShowing) else { return false }
        call = .waiting(until: now + limit)
        return true
    }

    /// The call could not be made: it ends as a timeout does.
    public mutating func stikDebugDidNotOpen() {
        if case .waiting = call { call = .timedOut }
    }

    /// One look of the wait, with what is read now (`debuggerAttached`). A
    /// debugger that is attached ends the wait and the preparation takes over
    /// at once; the deadline ends it as a timeout; and a wait that may not go
    /// on (Home is not showing, or the process cannot take the memory any
    /// more) ends quietly. `attachmentRead` is false for a look that read
    /// nothing, at the deadline of a wait the application is away from:
    /// `debuggerAttached` is then what an earlier read left, which a debugger
    /// that has gone since makes false, so it ends no wait; and the timeout it
    /// records leaves no attachment known, so that Home shows the timeout at
    /// once. The next read says what is attached.
    public mutating func waited(at now: TimeInterval, homeShowing: Bool, attachmentRead: Bool = true) -> StikDebugWait {
        guard case .waiting(let deadline) = call else { return .over }
        guard available, !policy.keepsGadgets, homeShowing, region == .unprepared else {
            call = .none
            return .over
        }
        if attachmentRead, debuggerAttached {
            call = .none
            return .debuggerAttached
        }
        if now >= deadline {
            if !attachmentRead { debuggerAttached = false }
            call = .timedOut
            return .over
        }
        return .keepWaiting
    }

    /// A start ends the wait, and with it the timeout's words: the guest
    /// starts on the engine it would have.
    public mutating func endedWait() {
        call = .none
    }

    /// Why a start that did not use the JIT did not, for the line a launch
    /// logs; nil when it used it.
    public var fallbackWhenNotUsed: JitAnswer? {
        guard !nextStartUsesJit else { return nil }
        if !available { return .unsupported }
        if policy.keepsGadgets { return .disabled }
        switch region {
        case .prepared: return .otherSettings
        case .failed: return .failed
        case .unprepared, .preparing: return .noDebugger
        }
    }
}
