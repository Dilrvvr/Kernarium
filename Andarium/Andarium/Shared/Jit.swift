// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import GuestHostCore

// The JIT's policy and words. They live in the application target, not in
// AndariumCore. What the application and Deckarium share (the request, the
// answer, the status and the coordinator that drives them) is GuestHostCore's.

/// What a launch says about the JIT engine, resolved once from both settings
/// that can state it (`GuestHostCore.JitLaunchPolicy`). A person's launch
/// states nothing: the JIT follows the debugger they attached (`JitStatus`). A
/// launch that automation measures states its engine, so that a run keeps the
/// engine its harness chose whatever is attached.
///
/// A gadgets statement by either setting wins over a JIT statement by the
/// other: `ANDARIUM_JIT=0` or `KERNARIUM_EXECUTION_ENGINE=gadgets` keeps the
/// gadgets, and `ANDARIUM_JIT=1` beside the second still logs that the JIT
/// was required and not used.
nonisolated extension JitLaunchPolicy {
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
    /// its launch does not keep the gadgets (`AppModel.decideStartOnJit`).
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

nonisolated extension JitStatus {
    /// Whether this build on this host can have the JIT: a device build on an
    /// iPhone or an iPad. The Simulator, the iPad app on a Mac and the iPad
    /// app on an Apple Vision Pro have no StikDebug and no executable memory
    /// to prepare, so they show no row and never ask a debugger anything.
    static func available(simulator: Bool, host: IPadAppHost) -> Bool {
        !simulator && host.hasHomeScreen
    }

    /// The line a start that did not use the JIT logs. Only a launch that
    /// required it says why: an ordinary start without a debugger is no
    /// fall-back and logs nothing.
    var fallbackLogWhenNotUsed: String? {
        guard policy.requiresJit else { return nil }
        return fallbackWhenNotUsed?.fallbackLog(application: "Andarium", engine: "gadget")
    }
}

#if !NO_JIT
/// Where this process runs, for the words of Home's JIT status: in its own
/// installation, or inside another application (`HostedRun`), where nothing
/// is opened from StikDebug's list and a new process means the host's.
nonisolated enum JitHosting: Equatable, Sendable {
    /// An ordinary install.
    case installed
    /// Another application hosts this process; `name` is what it shows for
    /// itself, nil where it gives none (`HostedRun.hostDisplayName`). The name
    /// is drawn in the status and goes nowhere else.
    case hosted(name: String?)

    /// Where the process runs whose executable the system says is at
    /// `executablePath` and whose main bundle is at `mainBundlePath`
    /// (`HostedRun.isHosted`); the name is the host's own, read from its
    /// Info.plist.
    static func of(executablePath: String?, mainBundlePath: String?) -> JitHosting {
        guard let executablePath,
            HostedRun.isHosted(executablePath: executablePath, mainBundlePath: mainBundlePath)
        else { return .installed }
        return .hosted(name: HostedRun.hostDisplayName(executablePath: executablePath))
    }
}

extension JitStatus.State {
    /// The row's look: its mark, title and the one step, with the words the
    /// design gave each state.
    var look: JitStatusLook { look(hosting: .installed) }

    /// The row's look where the process runs as `hosting` says. Only the
    /// steps that send the person to StikDebug's list change in a hosted run,
    /// where it holds the host and not Andarium: the off state, the CPU or
    /// memory that changed, and a preparation that failed.
    func look(hosting: JitHosting) -> JitStatusLook {
        switch (self, hosting) {
        case (.off, .hosted): .offHosted
        case (.needsReopen, .hosted(let name)): .needsReopenHosted(by: name)
        case (.failed, .hosted(let name)): .failedHosted(by: name)
        case (.off, _): .off
        case (.preparing, _): .preparing
        case (.active, _): .active
        case (.needsReopen, _): .needsReopen
        case (.failed, _): .failed
        case (.waiting, _): .waiting
        case (.timedOut, _): .timedOut
        }
    }
}
#endif

extension JitCoordinator.AskingStartResult {
    /// What the start record says of this decision, or nil for a start that
    /// was stopped: the JIT it found, and how the choice not to use it was
    /// made when a question settled it.
    var startRecordWords: (jit: StartRecord.Jit, choice: StartRecord.JitChoice?)? {
        switch self {
        case .stopped:
            return nil
        case .jit:
            return (.used, nil)
        case let .withoutJit(fallback, choice):
            let asked: StartRecord.JitChoice? =
                switch choice {
                case .asked: .asked
                case .remembered: .remembered
                case .none, .stated: nil
                }
            if choice == .stated { return (.stated, asked) }
            switch fallback.reason {
            case .disabled: return (.stated, asked)
            case .timedOut: return (.timedOut, asked)
            case .unavailable(let reason):
                let word: StartRecord.Jit =
                    switch reason {
                    case .noDebugger: .noDebugger
                    case .failed: .failed
                    case .otherSettings: .otherSettings
                    case .stillPreparing: .stillPreparing
                    case .unsupported: .unsupported
                    }
                return (word, asked)
            }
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
