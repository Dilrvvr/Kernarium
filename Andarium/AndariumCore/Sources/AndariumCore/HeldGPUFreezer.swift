// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// A guest process with a request waiting behind the held GPU, as the runtime
/// reports it (`kernarium_runtime_read_gpu_waiters`).
public struct GPUWaiter: Equatable, Hashable, Sendable {
    public var pid: UInt32
    /// The command name the guest kernel gave the process, at most 15 bytes.
    /// It is the guest's own text: it is compared, and never put in a command.
    public var command: String

    public init(pid: UInt32, command: String) {
        self.pid = pid
        self.command = command
    }
}

/// What the runtime says of the held GPU's waiters at one instant.
public struct GPUWaiterReading: Equatable, Sendable {
    /// Whether the GPU is held: nobody waits behind an open gate.
    public var held: Bool
    public var waiters: [GPUWaiter]

    public init(held: Bool, waiters: [GPUWaiter]) {
        self.held = held
        self.waiters = waiters
    }
}

/// The audio service's player list: what `dumpsys audio` prints of each player
/// ("AudioPlaybackConfiguration piid:71 deviceIds:[] type:android.media.AudioTrack
/// u/pid:10129/4160 state:started attr:...").
public enum AudioPlaybackList {
    /// The dump's lines that name its playback monitor, and the player lines
    /// under it: the first says the dump is the one the parser knows, even when
    /// no player is listed.
    public static let command = "dumpsys audio | grep -E 'PlaybackActivityMonitor|AudioPlaybackConfiguration piid'"

    /// The processes with a player that is started now, or nil when the dump
    /// is not one the parser knows: it names no playback monitor (an empty
    /// dump, a failed service, a format that changed), or one of its player
    /// lines has no state or owner the parser can read. Nothing can be said of
    /// the processes then, and a dump that is not understood is never "no
    /// player".
    public static func startedPlayers(_ text: String) -> Set<UInt32>? {
        var namesMonitor = false
        var pids: Set<UInt32> = []
        for line in text.split(whereSeparator: \.isNewline) {
            if line.contains("PlaybackActivityMonitor") { namesMonitor = true }
            guard line.contains("AudioPlaybackConfiguration") else { continue }
            let tokens = line.split(whereSeparator: { $0 == " " || $0 == "\t" })
            guard tokens.contains(where: { $0.hasPrefix("state:") }),
                let owner = tokens.first(where: { $0.hasPrefix("u/pid:") })
            else { return nil }
            // "u/pid:10129/4160": the user, then the process.
            let parts = owner.dropFirst("u/pid:".count).split(separator: "/")
            guard parts.count == 2, let pid = UInt32(parts[1]) else { return nil }
            if tokens.contains("state:started") { pids.insert(pid) }
        }
        return namesMonitor ? pids : nil
    }
}

/// What the activity manager says of the services its processes run: whether a
/// process runs a foreground service of its own, and which process its
/// importance comes from. The lru list cannot tell a process that runs a
/// foreground service from one that is "FGS" only because another app's
/// foreground service is bound to it (Chrome's GPU process while the browser
/// plays), and this dump can.
public enum ServiceHosts {
    /// The dump's process records, with the lines of each that say what its
    /// services are, and the importance section that says where each
    /// process's importance comes from. The filter keeps nothing the guest can
    /// put in the command.
    public static let command =
        #"dumpsys activity processes | grep -E '^  \*[A-Z]+\* UID|mHasForegroundServices=|currentHostingComponentTypes=|^    (Proc|PERS) *#|<=Proc\{'"#

    /// The process that gives another its importance: "585:system/1000".
    public struct Source: Equatable, Hashable, Sendable {
        public var pid: UInt32
        /// The process name ("com.android.chrome"): its part before the first
        /// ':' is the package.
        public var name: String
        public var uid: String

        public init(pid: UInt32, name: String, uid: String) {
            self.pid = pid
            self.name = name
            self.uid = uid
        }
    }

    public struct Host: Equatable, Sendable {
        /// The process runs a foreground service of its own.
        public var runsForegroundService: Bool
        /// The process its importance comes from, when the dump names one.
        public var source: Source?

        public init(runsForegroundService: Bool, source: Source? = nil) {
            self.runsForegroundService = runsForegroundService
            self.source = source
        }
    }

    /// The bit of `currentHostingComponentTypes` that says a foreground
    /// service runs in the process.
    private static let foregroundServiceType: UInt64 = 0x100

    private struct Record {
        var types: [UInt64] = []
        var flagged = false
        var malformed = false
    }

    /// The records the dump holds, by pid, or nil when it holds none the
    /// parser knows. A record is known when it has exactly one hosting line
    /// and no line the parser cannot read; a pid that two records claim is
    /// known to nobody. A process runs a foreground service of its own when
    /// either the hosting bit or the `mHasForegroundServices=true` line says
    /// so. Its source is the one the line right after its first line of the
    /// importance section names. The dump prints that section twice, each
    /// print beginning with the section's first process: a process listed
    /// twice in one print, or whose prints name different sources, is known
    /// to nobody (a process name that holds a line break could forge a line).
    public static func parse(_ text: String) -> [UInt32: Host]? {
        var records: [UInt32: Record] = [:]
        var claimed: Set<UInt32> = []
        var listings: [UInt32: [Source?]] = [:]
        var untrusted: Set<UInt32> = []
        var firstListed: UInt32?
        var printed: Set<UInt32> = []
        var current: UInt32?
        var awaiting: UInt32?
        for raw in text.split(whereSeparator: \.isNewline) {
            let line = raw.trimmingCharacters(in: .whitespaces)
            if let pid = awaiting {
                awaiting = nil
                if let source = source(in: line), var list = listings[pid], !list.isEmpty {
                    list[list.count - 1] = source
                    listings[pid] = list
                    continue
                }
            }
            if line.hasPrefix("*APP* UID ") || line.hasPrefix("*PERS* UID ") {
                guard let token = line.split(separator: " ").last, token.hasSuffix("}"),
                    let identity = identity(token.dropLast())
                else {
                    current = nil
                    continue
                }
                current = identity.pid
                if records[identity.pid] != nil { claimed.insert(identity.pid) }
                records[identity.pid] = Record()
                continue
            }
            if line.hasPrefix("Proc #") || line.hasPrefix("PERS #") {
                current = nil
                if let pid = pid(ofImportanceLine: line) {
                    if firstListed == nil {
                        firstListed = pid
                    } else if pid == firstListed {
                        printed = []
                    }
                    if !printed.insert(pid).inserted { untrusted.insert(pid) }
                    listings[pid, default: []].append(nil)
                    awaiting = pid
                }
                continue
            }
            guard let pid = current else { continue }
            if line.hasPrefix("currentHostingComponentTypes=") {
                let value = line.dropFirst("currentHostingComponentTypes=".count).prefix { $0 != " " }
                if value.hasPrefix("0x"), let types = UInt64(value.dropFirst(2), radix: 16) {
                    records[pid]?.types.append(types)
                } else {
                    records[pid]?.malformed = true
                }
            } else if line.hasPrefix("mHasForegroundServices=") {
                switch line.dropFirst("mHasForegroundServices=".count).prefix(while: { $0 != " " }) {
                case "true": records[pid]?.flagged = true
                case "false": break
                default: records[pid]?.malformed = true
                }
            }
        }
        var hosts: [UInt32: Host] = [:]
        for (pid, record) in records where !claimed.contains(pid) && !record.malformed && record.types.count == 1 {
            let named = listings[pid] ?? []
            guard !untrusted.contains(pid), Set(named.compactMap { $0 }).count <= 1 else { continue }
            let own = record.types[0] & foregroundServiceType != 0 || record.flagged
            hosts[pid] = Host(runsForegroundService: own, source: named.first ?? nil)
        }
        return hosts.isEmpty ? nil : hosts
    }

    /// "1797:android.ext.services/u0a114".
    private static func identity(_ token: Substring) -> (pid: UInt32, name: String, uid: String)? {
        guard let colon = token.firstIndex(of: ":"), let pid = UInt32(token[..<colon]),
            let slash = token.lastIndex(of: "/"), colon < slash
        else { return nil }
        let name = token[token.index(after: colon)..<slash]
        let uid = token[token.index(after: slash)...]
        guard !name.isEmpty, !uid.isEmpty else { return nil }
        return (pid, String(name), String(uid))
    }

    /// The process an importance line ("Proc #17: vis  F/ /BFGS  LCMNFUATI
    /// t: 0 1797:android.ext.services/u0a114 (service)") is of.
    private static func pid(ofImportanceLine line: String) -> UInt32? {
        for token in line.split(separator: " ") where !token.hasPrefix("#") {
            if let identity = identity(token) { return identity.pid }
        }
        return nil
    }

    /// "android.ext.services/.notification.Assistant<=Proc{585:system/1000}".
    private static func source(in line: String) -> Source? {
        guard let start = line.range(of: "<=Proc{"), let end = line[start.upperBound...].firstIndex(of: "}"),
            let identity = identity(line[start.upperBound..<end])
        else { return nil }
        return Source(pid: identity.pid, name: identity.name, uid: identity.uid)
    }
}

/// Which guest processes the app freezes while it holds the guest's GPU, and
/// the commands that do it.
///
/// A guest process that waits on the held GPU for longer than its own watchdog
/// allows ends itself (Chrome's GPU process, 110 seconds in). Android's own
/// freezer stops such a process without the watchdog's clock running, and the
/// app thaws it when the GPU is released. Only a process that can be frozen
/// without the person or the media noticing is: it is an app's, not persistent,
/// hosts no activity, plays no sound, runs no foreground service of its own
/// (one that is foreground only through a service of its own app, the same
/// package and uid, that is bound to it may be frozen), and is still the
/// process the runtime named (a pid the guest reused is another process).
public enum HeldGPUFreezePolicy {
    /// The most processes frozen in one hold.
    public static let freezesPerHold = 8
    /// The tries to thaw a process at one release.
    public static let unfreezeAttempts = 3
    /// How often the waiters are read while the GPU is held.
    public static let readInterval = Duration.seconds(1)
    /// How long the guest's shell gets for one freeze or thaw, and for one
    /// listing.
    public static let commandLimit = Duration.seconds(5)
    public static let listingLimit = Duration.seconds(10)
    /// How long the wake key waits for the thaw of its release before it goes
    /// without it (the thaw goes on).
    public static let thawWait = Duration.milliseconds(1500)
    /// How often a process that Android did not thaw is tried again while the
    /// application is in front.
    public static let thawRetryInterval = Duration.seconds(10)

    public enum Refusal: Equatable, Sendable {
        /// The process is not in the activity manager's list.
        case notListed
        /// The pid is another process's now: its name is not the waiter's.
        case anotherProcess
        /// Not an app's process: the system's, or the shell's.
        case notAnApp
        case persistent
        /// Runs a foreground service of its own, or is foreground through a
        /// service whose record the guest did not give.
        case foregroundService
        /// Foreground only because a process of another app, or the system,
        /// runs a foreground service that is bound to it.
        case foregroundThroughAnother
        case hostsActivities
        /// Its `act:` field is one the parser does not know.
        case activitiesUnknown
        case playsSound
        /// The hold's freezes are used up.
        case limit
    }

    public enum Verdict: Equatable, Sendable {
        case freeze
        case refuse(Refusal)
    }

    /// An app's uid ("u0a118"), not a system one.
    public static func isApp(_ process: AndroidProcess) -> Bool {
        process.user != nil
    }

    /// Whether the command name the kernel gave a process is the one the
    /// activity manager's name for it leaves: the kernel keeps the last 15
    /// bytes of a process name. An empty command names nothing.
    public static func commandMatches(command: String, processName: String) -> Bool {
        let wanted = Array(command.utf8)
        guard !wanted.isEmpty, wanted.count <= 15 else { return false }
        let name = Array(processName.utf8)
        return name.suffix(15) == wanted[...]
    }

    /// How far a waiter gets through the conditions that need nothing but the
    /// two listings.
    private enum Screened {
        case refuse(Refusal)
        /// Not a foreground service: nothing more to read.
        case freeze
        /// "FGS" or "BFGS": it is frozen only when the services' records say
        /// the foreground is not its own.
        case foreground(AndroidProcess)
    }

    private static func screen(for waiter: GPUWaiter, processes: [AndroidProcess], playing: Set<UInt32>) -> Screened {
        guard let process = processes.first(where: { $0.pid == waiter.pid }) else { return .refuse(.notListed) }
        guard commandMatches(command: waiter.command, processName: process.name) else { return .refuse(.anotherProcess) }
        guard isApp(process) else { return .refuse(.notAnApp) }
        guard !process.isPersistent else { return .refuse(.persistent) }
        guard !process.activitiesUnknown else { return .refuse(.activitiesUnknown) }
        guard !process.hostsActivities else { return .refuse(.hostsActivities) }
        guard !playing.contains(process.pid) else { return .refuse(.playsSound) }
        return process.isForegroundService ? .foreground(process) : .freeze
    }

    /// Whether the waiter passes every condition but the last, which needs the
    /// services' records: the guest is asked for them only then.
    public static func needsServiceHosts(for waiter: GPUWaiter, processes: [AndroidProcess], playing: Set<UInt32>) -> Bool {
        if case .foreground = screen(for: waiter, processes: processes, playing: playing) { return true }
        return false
    }

    /// Whether to freeze `waiter`: every condition holds, in the order of the
    /// cheapest to read. A foreground service is frozen only when its record is
    /// known, it runs no foreground service of its own, and its importance
    /// comes from another process of its own app (the same package and uid);
    /// anything else the guest did not say is refused.
    public static func verdict(
        for waiter: GPUWaiter, processes: [AndroidProcess], playing: Set<UInt32>,
        hosts: [UInt32: ServiceHosts.Host]? = nil
    ) -> Verdict {
        switch screen(for: waiter, processes: processes, playing: playing) {
        case .refuse(let refusal):
            return .refuse(refusal)
        case .freeze:
            return .freeze
        case .foreground(let process):
            guard let host = hosts?[process.pid], !host.runsForegroundService,
                let source = host.source, source.pid != process.pid,
                let package = packagePart(of: process.name), let sourcePackage = packagePart(of: source.name)
            else { return .refuse(.foregroundService) }
            // The same uid is not the same app: packages that share a uid are
            // two apps.
            return source.uid == process.uid && sourcePackage == package ? .freeze : .refuse(.foregroundThroughAnother)
        }
    }

    /// The package of a process name: the part before the first ':', or nil
    /// when there is none.
    private static func packagePart(of name: String) -> String? {
        let package = name.prefix { $0 != ":" }
        return package.isEmpty ? nil : String(package)
    }

    /// The commands are made of the pid, a number, and nothing the guest says.
    public static func freezeCommand(pid: UInt32) -> String { "am freeze --sticky \(pid)" }
    public static func unfreezeCommand(pid: UInt32) -> String { "am unfreeze \(pid)" }

    /// The kernel's name of the process that holds a pid now. Read with the pid
    /// alone, like the freeze and the thaw.
    public static func commCommand(pid: UInt32) -> String { "cat /proc/\(pid)/comm" }

    /// Whether a pid still names the process the app recorded.
    public enum Identity: Equatable, Sendable {
        case same
        /// Nothing holds the pid any more.
        case gone
        /// Another process holds it.
        case replaced
        /// The guest did not say: neither is proven.
        case unknown
    }

    /// What reading the comm of a pid proves of it. A shell that failed, or
    /// answered with anything but the file or its absence (`cat` ends with 1
    /// for a file that is not there), proves nothing.
    public static func identity(recorded command: String, reading output: GuestShellOutput?) -> Identity {
        guard let output, let exitCode = output.exitCode else { return .unknown }
        switch exitCode {
        case 0:
            let name = output.text.trimmingCharacters(in: .whitespacesAndNewlines)
            return !command.isEmpty && name == command ? .same : .replaced
        case 1:
            return .gone
        default:
            return .unknown
        }
    }

    /// "Freezing process NAME (4160) sticky=true".
    public static func freezeConfirmed(_ output: GuestShellOutput) -> Bool {
        output.exitCode == 0 && output.text.contains("Freezing process")
    }

    /// "Unfreezing process NAME (4160) sticky=false".
    public static func unfreezeConfirmed(_ output: GuestShellOutput) -> Bool {
        output.exitCode == 0 && output.text.contains("Unfreezing process")
    }
}

/// What the app has frozen in one guest run, and what it has decided of the
/// waiters of the hold under way. Pure: the session carries it out.
public struct HeldGPUFreezeBook: Equatable, Sendable {
    /// What the run has done, as counts: nothing here names a process.
    public struct Counts: Equatable, Sendable {
        /// Freezes that Android confirmed, and freezes that were issued and
        /// not confirmed (counted frozen: the command may have taken effect).
        public var freezes = 0
        public var unconfirmedFreezes = 0
        /// Waiters the policy refused.
        public var refusals = 0
        /// Thaws that Android confirmed, tries that were repeated, and
        /// processes left frozen after their tries.
        public var unfreezes = 0
        public var unfreezeRetries = 0
        public var unfreezeFailures = 0
        /// Processes found gone, or replaced under their pid, at a thaw.
        public var unfreezeGone = 0

        public init() {}
    }

    /// A process the app froze: its pid and the command name it was named by.
    public struct Frozen: Equatable, Sendable {
        public var pid: UInt32
        public var command: String
        /// The hold it was frozen in (`HeldGPUFreezeSession` numbers them): a
        /// release thaws the processes of the holds that ended before it.
        public var generation: Int
    }

    /// Frozen, or issued a freeze that was not confirmed, and not thawed yet:
    /// in the order they were frozen.
    public private(set) var frozen: [Frozen] = []
    /// The waiters the hold under way has decided: frozen or refused.
    private var decided: Set<GPUWaiter> = []
    public private(set) var freezesThisHold = 0
    public private(set) var counts = Counts()

    public init() {}

    public var freezeRoom: Int { max(HeldGPUFreezePolicy.freezesPerHold - freezesThisHold, 0) }

    /// A hold begins: it decides its waiters afresh and has its own freezes.
    public mutating func beginHold() {
        decided = []
        freezesThisHold = 0
    }

    /// The waiters nothing was decided of in this hold, and that are not
    /// frozen already.
    public func undecided(_ waiters: [GPUWaiter]) -> [GPUWaiter] {
        waiters.filter { waiter in
            !decided.contains(waiter) && !frozen.contains(where: { $0.pid == waiter.pid })
        }
    }

    public mutating func refuse(_ waiter: GPUWaiter) {
        decided.insert(waiter)
        counts.refusals += 1
    }

    /// A freeze was issued for `waiter`: it counts as frozen whatever Android
    /// answered, because a command that was not confirmed may have run.
    public mutating func froze(_ waiter: GPUWaiter, confirmed: Bool, generation: Int) {
        decided.insert(waiter)
        freezesThisHold += 1
        if confirmed { counts.freezes += 1 } else { counts.unconfirmedFreezes += 1 }
        if !frozen.contains(where: { $0.pid == waiter.pid }) {
            frozen.append(Frozen(pid: waiter.pid, command: waiter.command, generation: generation))
        }
    }

    /// The processes frozen in holds that ended before `limit`: the ones a
    /// release has asked to thaw.
    public func released(before limit: Int) -> [Frozen] {
        frozen.filter { $0.generation < limit }
    }

    /// A thaw was confirmed.
    public mutating func thawed(_ pid: UInt32) {
        frozen.removeAll { $0.pid == pid }
        counts.unfreezes += 1
    }

    /// The pid is gone, or another process holds it: there is nothing to
    /// thaw, and it is not tried again.
    public mutating func found(gone pid: UInt32) {
        frozen.removeAll { $0.pid == pid }
        counts.unfreezeGone += 1
    }

    public mutating func retriedThaw() { counts.unfreezeRetries += 1 }
    public mutating func leftFrozen() { counts.unfreezeFailures += 1 }

    /// The run ended or the guest restarted: nothing of it holds.
    public mutating func forget() {
        self = HeldGPUFreezeBook()
    }
}

extension Duration {
    /// The seconds of a duration, for a timer.
    var timeInterval: TimeInterval { Double(components.seconds) + Double(components.attoseconds) / 1e18 }
}

/// What a thaw came to.
public struct HeldGPUThaw: Equatable, Sendable {
    public var thawed = 0
    /// The processes still frozen after their tries.
    public var unconfirmed = 0
    public var retries = 0
    /// The processes found gone, or replaced by another under the same pid.
    public var gone = 0
}

/// Freezes the waiters of the held GPU and thaws them, over the guest's shell.
///
/// `beginHold` starts reading the waiters once a second and freezing the new
/// ones that the policy allows; `unfreeze` thaws everything frozen, with
/// `HeldGPUFreezePolicy.unfreezeAttempts` tries each; the processes that
/// stay frozen are tried again at the next `unfreeze` of the run. A freeze and
/// a thaw never overlap: a thaw waits for the freeze in flight and takes the
/// process it froze, and a freeze that has not begun when the hold ends does
/// not begin. Whatever fails (the guest cannot be asked, the shell throws) leaves
/// the hold as it is without a freeze.
public actor HeldGPUFreezeSession {
    public typealias Log = @Sendable (String) -> Void

    /// The hold the session is watching, and the one it has decided waiters
    /// of. Read from outside the actor: the hold ends at the release, and a
    /// tick that has not begun must see it.
    private final class Signals: @unchecked Sendable {
        private let lock = NSLock()
        private var holdGeneration = 0
        /// The holds numbered below this have been released: what they froze
        /// is to be thawed. A hold that begins later is not.
        private var released = 0
        private var watching = false
        private var loop: Task<Void, Never>?
        private var frozen = 0

        func begin() -> Int {
            lock.withLock {
                loop?.cancel()
                holdGeneration += 1
                watching = true
                return holdGeneration
            }
        }

        func attach(_ task: Task<Void, Never>, to generation: Int) {
            lock.withLock {
                if holdGeneration == generation, watching { loop = task } else { task.cancel() }
            }
        }

        func end() {
            lock.withLock {
                holdGeneration += 1
                watching = false
                loop?.cancel()
                loop = nil
            }
        }

        /// The hold ends at a release.
        func release() {
            lock.withLock {
                holdGeneration += 1
                watching = false
                loop?.cancel()
                loop = nil
                released = holdGeneration
            }
        }

        var releasedBefore: Int { lock.withLock { released } }

        func isCurrent(_ generation: Int) -> Bool {
            lock.withLock { watching && holdGeneration == generation }
        }

        var currentGeneration: Int { lock.withLock { holdGeneration } }

        /// A freeze is about to be issued for `generation`, and says whether
        /// it may: it may not once the hold has ended. The mark is made in the
        /// same step as the check, so that a release that finds nothing marked
        /// is followed by no freeze.
        func beginFreeze(_ generation: Int) -> Bool {
            lock.withLock {
                guard watching, holdGeneration == generation else { return false }
                frozen += 1
                return true
            }
        }

        var hasFrozen: Bool { lock.withLock { frozen > 0 } }
        func setFrozen(_ count: Int) { lock.withLock { frozen = count } }
    }

    private let shell: any GuestShell
    private let readWaiters: @Sendable () async -> GPUWaiterReading?
    private let guestCanBeAsked: @Sendable () async -> Bool
    private let wait: @Sendable (Duration) async -> Void
    private let log: Log
    private let signals = Signals()
    private var book = HeldGPUFreezeBook()
    /// The hold the book has begun, to begin it once.
    private var bookGeneration = 0
    private var busy = false
    private var queued: [CheckedContinuation<Void, Never>] = []
    /// The thaw that runs, which a call that comes meanwhile joins.
    private var thawing: Task<HeldGPUThaw, Never>?

    /// `readWaiters` reads the runtime off the main thread; `guestCanBeAsked`
    /// says whether the guest answers a shell now; `wait` is how the loop
    /// waits between readings (real time unless a test says otherwise).
    public init(
        shell: any GuestShell,
        readWaiters: @escaping @Sendable () async -> GPUWaiterReading?,
        guestCanBeAsked: @escaping @Sendable () async -> Bool = { true },
        wait: @escaping @Sendable (Duration) async -> Void = { try? await Task.sleep(for: $0) },
        log: @escaping Log = { _ in }
    ) {
        self.shell = shell
        self.readWaiters = readWaiters
        self.guestCanBeAsked = guestCanBeAsked
        self.wait = wait
        self.log = log
    }

    // MARK: From outside the actor

    /// The GPU is held and the guest keeps running: reads the waiters once a
    /// second until the hold ends.
    public nonisolated func beginHold() {
        let generation = openHold()
        let task = Task { [self] in
            while !Task.isCancelled, signals.isCurrent(generation) {
                await tick(generation: generation)
                guard !Task.isCancelled, signals.isCurrent(generation) else { return }
                await wait(HeldGPUFreezePolicy.readInterval)
            }
        }
        signals.attach(task, to: generation)
    }

    /// The hold begins, with no reading loop: a test reads by hand (`tick`).
    nonisolated func openHold() -> Int {
        signals.begin()
    }

    /// The hold ends: nothing more is frozen for it.
    public nonisolated func endHold() {
        signals.end()
    }

    /// The hold ends at a release: nothing more is frozen for it. Says whether
    /// anything may be frozen, which is whether a thaw is due.
    @discardableResult
    public nonisolated func release() -> Bool {
        signals.release()
        return signals.hasFrozen
    }

    /// Whether anything may be frozen: when not, a release has nothing to
    /// thaw and issues no command.
    public nonisolated var mayHaveFrozen: Bool { signals.hasFrozen }

    // MARK: Reading and freezing

    /// One reading of the waiters, and the freezes it brings. The loop calls
    /// it; a test calls it by hand.
    public func tick(generation: Int? = nil) async {
        await enter()
        defer { leave() }
        let generation = generation ?? currentGeneration
        guard signals.isCurrent(generation) else { return }
        if bookGeneration != generation {
            bookGeneration = generation
            book.beginHold()
        }
        guard await guestCanBeAsked(), signals.isCurrent(generation) else { return }
        guard let reading = await readWaiters(), reading.held, signals.isCurrent(generation) else { return }
        let fresh = book.undecided(reading.waiters)
        guard !fresh.isEmpty else { return }
        guard book.freezeRoom > 0 else {
            for waiter in fresh { book.refuse(waiter) }
            log("Andarium: guest GPU waiters not frozen: the freezes of this hold are used up (\(fresh.count))")
            return
        }
        // Both listings, or neither: a process is judged on what the guest
        // says of both, and a listing that failed is read again next time.
        let processes: [AndroidProcess]
        switch await processList() {
        case .failed: return
        case .unrecognized: return refuseUnrecognized(fresh)
        case .value(let value): processes = value
        }
        let playing: Set<UInt32>
        switch await playbackList() {
        case .failed: return
        case .unrecognized: return refuseUnrecognized(fresh)
        case .value(let value): playing = value
        }
        guard signals.isCurrent(generation) else { return }
        // The services' records are read once, and only when a waiter passed
        // everything else and is a foreground service: a failed read is read
        // again next time, and one that is not understood refuses those waiters.
        var judged = fresh
        var hosts: [UInt32: ServiceHosts.Host]?
        let candidates = judged.filter {
            HeldGPUFreezePolicy.needsServiceHosts(for: $0, processes: processes, playing: playing)
        }
        if !candidates.isEmpty {
            switch await serviceHosts() {
            case .failed:
                // Read again at the next tick; the other waiters are judged
                // without it, as they were before the records were read.
                judged.removeAll { candidates.contains($0) }
            case .unrecognized:
                guard signals.isCurrent(generation) else { return }
                refuseUnrecognized(candidates)
                judged.removeAll { candidates.contains($0) }
            case .value(let value): hosts = value
            }
            guard signals.isCurrent(generation) else { return }
        }
        var frozenNow = 0
        var refusedNow = 0
        var foregroundNow = 0
        var borrowedNow = 0
        for waiter in judged {
            switch HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: playing, hosts: hosts) {
            case .refuse(let refusal):
                book.refuse(waiter)
                refusedNow += 1
                if refusal == .foregroundService { foregroundNow += 1 }
                if refusal == .foregroundThroughAnother { borrowedNow += 1 }
            case .freeze:
                guard book.freezeRoom > 0 else {
                    book.refuse(waiter)
                    refusedNow += 1
                    continue
                }
                // A release that landed in this tick ends it: the waiters that
                // are left are not asked anything, and their thaw may begin.
                guard signals.isCurrent(generation) else { return }
                // The process the lists judged may be gone and its pid held by
                // another since: the comm is read right before the command.
                let named = try? await shell.run(
                    HeldGPUFreezePolicy.commCommand(pid: waiter.pid), limit: HeldGPUFreezePolicy.commandLimit)
                switch HeldGPUFreezePolicy.identity(recorded: waiter.command, reading: named) {
                case .same:
                    break
                case .gone, .replaced:
                    book.refuse(waiter)
                    refusedNow += 1
                    continue
                case .unknown:
                    // Neither is proven: not frozen now, read again next time.
                    continue
                }
                guard signals.beginFreeze(generation) else { return }
                let output = try? await shell.run(
                    HeldGPUFreezePolicy.freezeCommand(pid: waiter.pid), limit: HeldGPUFreezePolicy.commandLimit)
                book.froze(
                    waiter, confirmed: output.map(HeldGPUFreezePolicy.freezeConfirmed) ?? false, generation: generation)
                signals.setFrozen(book.frozen.count)
                frozenNow += 1
            }
        }
        let foreground = foregroundNow + borrowedNow == 0
            ? "" : " (\(foregroundNow) with a foreground service, \(borrowedNow) foreground through another app)"
        log("Andarium: guest GPU waiters: \(frozenNow) frozen, \(refusedNow) refused by the policy\(foreground) (\(book.counts.freezes) confirmed, \(book.counts.unconfirmedFreezes) unconfirmed in this run)")
    }

    private var currentGeneration: Int { signals.currentGeneration }

    /// What asking the guest for a list came to: its content, a command that
    /// failed (asked again at the next reading), or a content the parser does
    /// not know (never taken for a list of nothing).
    private enum Listing<Value> {
        case value(Value)
        case failed
        case unrecognized
    }

    /// A list of the guest that the parser cannot read: nothing is frozen on
    /// it, and the hold does not ask again for these waiters.
    private func refuseUnrecognized(_ waiters: [GPUWaiter]) {
        for waiter in waiters { book.refuse(waiter) }
        log("Andarium: guest GPU waiters not frozen: the guest's list is not in a format the policy knows (\(waiters.count))")
    }

    private func processList() async -> Listing<[AndroidProcess]> {
        guard let output = try? await shell.run(AndroidProcessList.command, limit: HeldGPUFreezePolicy.listingLimit),
            output.exitCode == 0
        else { return .failed }
        guard AndroidProcessList.isRecognized(output.text) else { return .unrecognized }
        return .value(AndroidProcessList.parse(output.text))
    }

    /// The filter's status again: 1 says it kept no line at all, which a dump
    /// of the activity manager's processes never is.
    private func serviceHosts() async -> Listing<[UInt32: ServiceHosts.Host]> {
        guard let output = try? await shell.run(ServiceHosts.command, limit: HeldGPUFreezePolicy.listingLimit),
            output.exitCode == 0 || output.exitCode == 1
        else { return .failed }
        // The filter keeps lines or ends with 1, never both: a body with
        // status 1 is not the command's own output.
        guard output.exitCode == 0, let hosts = ServiceHosts.parse(output.text) else { return .unrecognized }
        return .value(hosts)
    }

    /// A pipeline's status is the filter's: 1 says it kept no line at all,
    /// which a dump that names its monitor never is.
    private func playbackList() async -> Listing<Set<UInt32>> {
        guard let output = try? await shell.run(AudioPlaybackList.command, limit: HeldGPUFreezePolicy.listingLimit),
            output.exitCode == 0 || output.exitCode == 1
        else { return .failed }
        guard let players = AudioPlaybackList.startedPlayers(output.text) else { return .unrecognized }
        return .value(players)
    }

    // MARK: Thawing

    /// Thaws the processes that releases asked to thaw (`release`), with
    /// `HeldGPUFreezePolicy.unfreezeAttempts` tries each, after the freeze in
    /// flight. The ones that stay frozen are left for the next call. A hold
    /// that began since is neither ended nor thawed, and a call that comes
    /// while a thaw runs joins it and gets its result.
    @discardableResult
    public func unfreeze() async -> HeldGPUThaw {
        if let running = thawing {
            log("Andarium: guest GPU waiters: a thaw is already running")
            return await running.value
        }
        let task = Task { await thawReleased() }
        thawing = task
        return await task.value
    }

    private func thawReleased() async -> HeldGPUThaw {
        await enter()
        defer { leave() }
        var thaw = HeldGPUThaw()
        // The processes of the holds released so far, as they are when the
        // turn comes (the freeze in flight has ended by then) and as each
        // next one is taken: a release that comes while this runs is thawed
        // by it. A process that stays frozen is tried once in a pass.
        var tried: Set<UInt32> = []
        while let process = book.released(before: signals.releasedBefore).first(where: { !tried.contains($0.pid) }) {
            tried.insert(process.pid)
            var confirmed = false
            var gone = false
            for attempt in 1...HeldGPUFreezePolicy.unfreezeAttempts {
                let output = try? await shell.run(
                    HeldGPUFreezePolicy.unfreezeCommand(pid: process.pid), limit: HeldGPUFreezePolicy.commandLimit)
                if let output, HeldGPUFreezePolicy.unfreezeConfirmed(output) {
                    confirmed = true
                    break
                }
                // Not confirmed: the process may have died (Android's memory
                // killer, the app's own end) or its pid been reused. Neither
                // is thawed again, and neither stays in the book.
                let named = try? await shell.run(
                    HeldGPUFreezePolicy.commCommand(pid: process.pid), limit: HeldGPUFreezePolicy.commandLimit)
                switch HeldGPUFreezePolicy.identity(recorded: process.command, reading: named) {
                case .gone, .replaced:
                    gone = true
                case .same, .unknown:
                    break
                }
                if gone { break }
                if attempt < HeldGPUFreezePolicy.unfreezeAttempts {
                    book.retriedThaw()
                    thaw.retries += 1
                }
            }
            if gone {
                book.found(gone: process.pid)
                thaw.gone += 1
            } else if confirmed {
                book.thawed(process.pid)
                thaw.thawed += 1
            } else {
                book.leftFrozen()
                thaw.unconfirmed += 1
            }
        }
        signals.setFrozen(book.frozen.count)
        if thaw.thawed > 0 || thaw.unconfirmed > 0 || thaw.gone > 0 {
            log("Andarium: guest GPU waiters thawed: \(thaw.thawed), left frozen \(thaw.unconfirmed), gone \(thaw.gone), retried \(thaw.retries) (\(book.counts.unfreezes) thawed, \(book.counts.unfreezeFailures) failed in this run)")
        }
        // Cleared in the turn that found nothing more to thaw, so that a call
        // after it starts a thaw of its own.
        thawing = nil
        return thaw
    }

    /// The run ended, or its guest restarted: nothing of it is held, and
    /// nothing is thawed (the guest the processes were frozen in is gone).
    public func forget() async {
        signals.end()
        await enter()
        defer { leave() }
        book.forget()
        bookGeneration = 0
        signals.setFrozen(0)
    }

    /// What the run has frozen, for a test and for the report's counts.
    public var frozenPids: [UInt32] { book.frozen.map(\.pid) }
    public var counts: HeldGPUFreezeBook.Counts { book.counts }

    // MARK: One at a time

    /// Freezing and thawing take turns: the actor lets another call in while a
    /// shell command waits, so the turn is kept by hand.
    private func enter() async {
        if busy {
            await withCheckedContinuation { queued.append($0) }
        } else {
            busy = true
        }
    }

    private func leave() {
        if queued.isEmpty {
            busy = false
        } else {
            queued.removeFirst().resume()
        }
    }
}
