// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

// The JIT's policy and words. They live in the application target, not in
// AndariumCore.

/// What a launch says about the JIT engine, resolved once from both settings
/// that can state it. A person's launch states nothing: the JIT follows the
/// debugger they attached (`JitStatus`). A launch that automation measures
/// states its engine, so that a run keeps the engine its harness chose
/// whatever is attached.
///
/// A gadgets statement by either setting wins over a JIT statement by the
/// other: `ANDARIUM_JIT=0` or `KERNARIUM_EXECUTION_ENGINE=gadgets` keeps the
/// gadgets, and `ANDARIUM_JIT=1` beside the second still logs that the JIT
/// was required and not used.
nonisolated struct JitLaunchPolicy: Equatable, Sendable {
    /// The gadget engine, whatever is attached; an attached debugger is told to
    /// leave, and every start states the gadgets to the runtime (`StartEngine`).
    var keepsGadgets: Bool
    /// The JIT is required: the run says so when it started without it.
    var requiresJit: Bool

    /// The JIT is prepared when a compatible debugger is attached.
    static let automatic = JitLaunchPolicy(keepsGadgets: false, requiresJit: false)
    static let forceGadgets = JitLaunchPolicy(keepsGadgets: true, requiresJit: false)
    static let requireJit = JitLaunchPolicy(keepsGadgets: false, requiresJit: true)
    /// The JIT was required and the engine setting asks for the gadgets: the
    /// gadgets run, and the start logs why it ran without the JIT.
    static let requireJitBeatenByGadgets = JitLaunchPolicy(keepsGadgets: true, requiresJit: true)

    /// The setting a harness launch states the JIT with: "1" requires the
    /// JIT and "0" asks for the gadgets.
    static let jitSetting = "ANDARIUM_JIT"
    /// The runtime's own engine selection, which "gadgets" settles too.
    static let engineSetting = "KERNARIUM_EXECUTION_ENGINE"

    /// What `ANDARIUM_JIT` states, and nil when it states nothing: a launch
    /// that states it is a harness's.
    static func stated(in environment: [String: String]) -> JitLaunchPolicy? {
        switch environment[jitSetting] {
        case "1"?: .requireJit
        case "0"?: .forceGadgets
        default: nil
        }
    }

    /// The policy of a launch: one decision from both settings. The gadgets win
    /// when either states them; `ANDARIUM_JIT=1` is what requires the JIT.
    static func launch(in environment: [String: String]) -> JitLaunchPolicy {
        let jit = environment[jitSetting]
        return JitLaunchPolicy(
            keepsGadgets: jit == "0" || environment[engineSetting] == "gadgets",
            requiresJit: jit == "1")
    }
}

/// The engine one start runs on: the one decision of that start, which the
/// start record names and the runtime is told, so that they cannot differ. The
/// runtime reads `KERNARIUM_EXECUTION_ENGINE` only for a request that states
/// no engine, and the emulator refuses the JIT where no memory was prepared:
/// a start that states its engine never meets either.
nonisolated enum StartEngine: Equatable, Sendable {
    case jit
    case gadgets

    /// `jit` says the start found the JIT's memory prepared for its guest and
    /// its launch does not keep the gadgets (`AppModel.startOnJit`).
    init(jit: Bool) {
        self = jit ? .jit : .gadgets
    }

    /// What the start record names.
    var record: StartRecord.Engine {
        switch self {
        case .jit: .jit
        case .gadgets: .gadgets
        }
    }

    /// The runtime's `use_jit`: KERNARIUM_RUNTIME_ENGINE_JIT (1) or
    /// KERNARIUM_RUNTIME_ENGINE_GADGETS (2). Zero would leave the engine to the
    /// environment, which Andarium never does.
    var statement: UInt32 {
        switch self {
        case .jit: 1
        case .gadgets: 2
        }
    }
}

/// The guest memory and vCPU count the JIT's executable memory is prepared
/// for. The runtime prepares it once per process, for the guest at the time
/// (when Andarium opens, when Home is shown with a debugger attached, or at
/// the first start), so a guest that no longer fits it waits for the next
/// process (`AppModel.jitStatus`).
nonisolated struct JitShape: Equatable, Sendable {
    var memoryMiB: Int
    var processorCount: Int

    init(memoryMiB: Int, processorCount: Int) {
        self.memoryMiB = memoryMiB
        self.processorCount = processorCount
    }
}

/// What Andarium asks of a debugger that is attached.
nonisolated enum JitRequest: Equatable, Sendable {
    /// Prepare the executable memory for this guest.
    case prepare(JitShape)
    /// The launch keeps the gadget engine: tell the debugger to go, so the
    /// guest never runs under it.
    case detach

    var wantsJit: Bool {
        if case .prepare = self { true } else { false }
    }
}

/// What Home's "Turn on JIT" asks of StikDebug, and how long it waits for it:
/// the one URL StikDebug takes to attach to a process that is already running
/// and serve its script, and the bounds of the wait. Nothing else is sent.
nonisolated enum StikDebugRequest {
    /// The scheme the application declares in `LSApplicationQueriesSchemes`,
    /// which `canOpenURL` needs to say whether StikDebug is installed.
    static let scheme = "stikdebug"
    /// What `canOpenURL` is asked.
    static let probe = URL(string: "\(scheme)://")!
    /// The script StikDebug runs for the request: its bundled one that serves
    /// Andarium's request for executable memory.
    static let script = "universal.js"
    /// The wait for a debugger to attach after the call, in seconds.
    static let waitLimit: TimeInterval = 90
    /// How often the wait reads whether a debugger is attached.
    static let pollInterval = Duration.milliseconds(500)

    /// The call for the process `processIdentifier` of the application
    /// `bundleIdentifier`, which is read at run time: a sideloading tool signs
    /// a copy under another identifier. StikDebug brings the application back
    /// to the front by itself once it has the identifier.
    static func url(bundleIdentifier: String, processIdentifier: Int32) -> URL? {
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
nonisolated enum StikDebugCall: Equatable, Sendable {
    /// No call, or one that ended with the debugger attached or with a start.
    case none
    /// Called at some reading of the wait's clock: waits for a debugger until
    /// the deadline, in seconds of that clock.
    case waiting(until: TimeInterval)
    /// The call got no debugger in time, or could not be made.
    case timedOut
}

/// What one look of the wait found (`JitStatus.waited`).
nonisolated enum StikDebugWait: Equatable, Sendable {
    /// Nothing is attached yet; look again.
    case keepWaiting
    /// A debugger is attached: the existing preparation takes over.
    case debuggerAttached
    /// The wait is over: the deadline passed, or it may not go on.
    case over
}

/// What the runtime answered when asked to prepare the JIT
/// (`kernarium_runtime_prepare_jit`).
nonisolated enum JitAnswer: Equatable, Sendable {
    /// The executable memory is prepared; the start runs on the JIT.
    case ready
    /// This build cannot make executable memory.
    case unsupported
    /// No debugger is attached to Andarium.
    case noDebugger
    /// The debugger did not prepare the memory, or the memory did not run code.
    case failed
    /// The memory is prepared for another guest memory or vCPU count.
    case otherSettings
    /// The launch keeps the gadget engine; an attached debugger was told to
    /// leave.
    case disabled

    /// The answer for a `KERNARIUM_RUNTIME_JIT_` value; one this version does
    /// not know is a failure.
    init(runtimeValue: Int32) {
        switch runtimeValue {
        case 0: self = .ready
        case 1: self = .unsupported
        case 2: self = .noDebugger
        case 4: self = .otherSettings
        case 5: self = .disabled
        default: self = .failed
        }
    }

    /// The line a start that required the JIT and ran without it logs, in
    /// English, for the benchmark tooling that reads it; nil for an answer
    /// that is no such fall-back.
    var fallbackLog: String? {
        switch self {
        case .ready: nil
        case .disabled: "Started without JIT: the launch keeps the gadget engine."
        case .noDebugger: "Started without JIT: StikDebug is not connected."
        case .failed: "Started without JIT: StikDebug could not prepare it."
        case .otherSettings:
            "Started without JIT: the CPU or memory changed after StikDebug prepared it. Open Andarium from StikDebug again."
        case .unsupported: "Started without JIT: this copy of Andarium cannot use it."
        }
    }
}

/// Where the process stands with the JIT's executable memory, which it can
/// prepare once.
nonisolated enum JitRegion: Equatable, Sendable {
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

/// What Home says about the JIT, as one value: what the build and the launch
/// allow, what the process has done about the executable memory, and what is
/// read now (a debugger attached, the guest, whether it fits the memory). The
/// JIT turns on by itself when a compatible debugger answers; there is no
/// switch, so the value holds nothing the person set. What the person can do is
/// call StikDebug from Home (`call`), which only waits for a debugger to attach.
///
/// The model feeds it only through `read`, `began`, `ended` and the steps of
/// the call (`askStikDebug`, `stikDebugDidNotOpen`, `waited`, `endedWait`), so
/// every transition is a pure function of its inputs.
nonisolated struct JitStatus: Equatable, Sendable {
    /// What Home shows.
    enum State: Equatable, Sendable {
        /// The next start runs on gadgets: nothing is attached that has
        /// prepared the JIT, or the launch keeps the gadgets.
        case off
        /// A debugger is preparing the JIT, or is attached and about to.
        case preparing
        /// The memory is prepared for this guest: the next start uses the JIT.
        case active
        /// The memory is prepared for another guest memory or vCPU count: the
        /// next start runs on gadgets until Andarium is opened again.
        case needsReopen
        /// The debugger did not prepare the memory: gadgets for the rest of
        /// this process.
        case failed
        /// Home called StikDebug and waits for it to attach.
        case waiting
        /// Like `off`, after a call that got no debugger in time: the next
        /// start runs on gadgets, and Home may call again.
        case timedOut
    }

    /// This build on this device can run the guest on the JIT engine at all:
    /// an iPhone or iPad device build (`available(simulator:host:)`).
    var available: Bool
    /// What the launch says about the engine.
    var policy: JitLaunchPolicy
    /// Where the process stands with the executable memory.
    var region = JitRegion.unprepared
    /// Where Home's call to StikDebug stands. It shows only while nothing is
    /// attached and no memory is prepared or being prepared: a debugger that
    /// attaches ends it (`waited`, `began`).
    var call = StikDebugCall.none
    /// A debugger that serves the request is attached now. One that leaves
    /// ends the attachment the detach request was made for, so the next one
    /// is told to leave too.
    var debuggerAttached = false {
        didSet {
            if !debuggerAttached {
                detachAsked = false
                detachRearmed = false
            }
        }
    }
    /// The guest as it is now.
    var guest: JitShape?
    /// The prepared memory holds what the guest needs
    /// (`kernarium_runtime_loader_jit_matches_prepared`).
    var memoryFitsGuest = false
    /// The debugger attached now was already told to leave, for a launch that
    /// keeps gadgets.
    private(set) var detachAsked = false
    /// The answer to the detach request already made the next attachment
    /// eligible for another (`ended`).
    private var detachRearmed = false

    init(available: Bool, policy: JitLaunchPolicy = .automatic) {
        self.available = available
        self.policy = policy
    }

    /// Whether this build on this host can have the JIT: a device build on an
    /// iPhone or an iPad. The Simulator, the iPad app on a Mac and the iPad
    /// app on an Apple Vision Pro have no StikDebug and no executable memory
    /// to prepare, so they show no row and never ask a debugger anything.
    static func available(simulator: Bool, host: IPadAppHost) -> Bool {
        !simulator && host.hasHomeScreen
    }

    /// What Home shows.
    var state: State {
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
    /// and the launch does not keep the gadgets.
    var nextStartUsesJit: Bool {
        available && !policy.keepsGadgets && region == .prepared && memoryFitsGuest
    }

    /// Takes in what is read now: whether a compatible debugger is attached,
    /// the guest, and whether the prepared memory holds it.
    mutating func read(debuggerAttached: Bool, guest: JitShape?, memoryFitsGuest: Bool) {
        self.debuggerAttached = debuggerAttached
        self.guest = guest
        self.memoryFitsGuest = memoryFitsGuest
    }

    /// What to ask of the attached debugger for a guest of `shape`, or nil for
    /// nothing. A debugger that is not attached is asked nothing, so that no
    /// request stops in one that does not serve it; memory that is prepared,
    /// being prepared or given up on is not asked for again; and a launch
    /// that keeps the gadgets tells a debugger to leave once.
    func request(for shape: JitShape) -> JitRequest? {
        guard available, debuggerAttached else { return nil }
        if policy.keepsGadgets { return detachAsked ? nil : .detach }
        return region == .unprepared ? .prepare(shape) : nil
    }

    /// The request goes out.
    mutating func began(_ request: JitRequest) {
        switch request {
        case .prepare(let shape):
            region = .preparing(shape)
            call = .none
        case .detach: detachAsked = true
        }
    }

    /// The runtime answered the request. A debugger that left before it
    /// served the request leaves the memory unprepared, so a later attempt
    /// may still prepare it; a debugger that did not prepare it, or memory
    /// that did not run code, is the process's one failure.
    mutating func ended(_ request: JitRequest, with answer: JitAnswer) {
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
    /// does not keep the gadgets, StikDebug that can be opened, Home showing
    /// with no guest running, and the state Off (or Off after a call that
    /// timed out). Not while a debugger is attached or preparing, nor when the
    /// memory is prepared, needs a new process or failed: none of those is
    /// mended by another call.
    func offersTurnOn(stikDebugOpenable: Bool, homeShowing: Bool) -> Bool {
        guard available, !policy.keepsGadgets, stikDebugOpenable, homeShowing else { return false }
        return state == .off || state == .timedOut
    }

    /// The person asked: the status waits for a debugger until `limit` seconds
    /// after `now`. Nothing changes where the call is not offered.
    @discardableResult
    mutating func askStikDebug(
        at now: TimeInterval, stikDebugOpenable: Bool, homeShowing: Bool,
        limit: TimeInterval = StikDebugRequest.waitLimit
    ) -> Bool {
        guard offersTurnOn(stikDebugOpenable: stikDebugOpenable, homeShowing: homeShowing) else { return false }
        call = .waiting(until: now + limit)
        return true
    }

    /// The call could not be made: it ends as a timeout does.
    mutating func stikDebugDidNotOpen() {
        if case .waiting = call { call = .timedOut }
    }

    /// One look of the wait, with what is read now (`debuggerAttached`). A
    /// debugger that is attached ends the wait and the preparation takes over
    /// at once; the deadline ends it as a timeout; and a wait that may not go
    /// on (Home is not showing, or the process cannot take the memory any
    /// more) ends quietly.
    mutating func waited(at now: TimeInterval, homeShowing: Bool) -> StikDebugWait {
        guard case .waiting(let deadline) = call else { return .over }
        guard available, !policy.keepsGadgets, homeShowing, region == .unprepared else {
            call = .none
            return .over
        }
        if debuggerAttached {
            call = .none
            return .debuggerAttached
        }
        if now >= deadline {
            call = .timedOut
            return .over
        }
        return .keepWaiting
    }

    /// A start ends the wait, and with it the timeout's words: the guest
    /// starts on the engine it would have.
    mutating func endedWait() {
        call = .none
    }

    /// Why a start that did not use the JIT did not, for the line a launch
    /// that required it logs; nil when it used it.
    var fallbackWhenNotUsed: JitAnswer? {
        guard !nextStartUsesJit else { return nil }
        if !available { return .unsupported }
        if policy.keepsGadgets { return .disabled }
        switch region {
        case .prepared: return .otherSettings
        case .failed: return .failed
        case .unprepared, .preparing: return .noDebugger
        }
    }

    /// The line a start that did not use the JIT logs. Only a launch that
    /// required it says why: an ordinary start without a debugger is no
    /// fall-back and logs nothing.
    var fallbackLogWhenNotUsed: String? {
        guard policy.requiresJit else { return nil }
        return fallbackWhenNotUsed?.fallbackLog
    }
}

extension JitStatus.State {
    /// The row's look: its mark, title and the one step, with the words the
    /// design gave each state.
    var look: JitStatusLook {
        switch self {
        case .off: .off
        case .preparing: .preparing
        case .active: .active
        case .needsReopen: .needsReopen
        case .failed: .failed
        case .waiting: .waiting
        case .timedOut: .timedOut
        }
    }
}

/// The stored value of the JIT switch that earlier versions kept. The JIT has
/// no switch now, so the value means nothing and a person's launch removes it.
struct RetiredJitSwitch {
    /// The stored value's key in the defaults database.
    static let key = "andarium.jit"

    private let defaults: UserDefaults

    init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
    }

    /// Removes the value if there is one. A version that has the switch reads
    /// an absent value as off, as it did for an install that never chose.
    func remove() {
        defaults.removeObject(forKey: Self.key)
    }
}
