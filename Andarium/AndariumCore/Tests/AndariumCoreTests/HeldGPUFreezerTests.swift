// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

// MARK: Fixtures

/// What `dumpsys activity lru` prints of a few processes: Chrome's GPU service
/// (a client of an activity, no activities of its own), the browser (activities),
/// a persistent app service, and the system's.
private func lruText(
    _ entries: [(pid: UInt32, name: String, uid: String, label: String, act: String)], state: String = "TRNB",
    states: [UInt32: String] = [:]
) -> String {
    let lines = entries.map { entry in
        let suffix = entry.act.isEmpty ? "" : " act:\(entry.act)"
        let state = states[entry.pid] ?? state
        return "  #\(entry.pid % 90): \(entry.label) \(state) -------TI \(entry.pid):\(entry.name)/\(entry.uid)\(suffix)"
    }
    // The launcher is in every list the guest prints, with the activities it hosts.
    let launcher = "  #98: home     HOME --------I 1559:org.lineageos.setupwizard/1000 act:activities|recents"
    return (["ACTIVITY MANAGER LRU PROCESSES (dumpsys activity lru)", "  Activities:", launcher, "  Other:"] + lines)
        .joined(separator: "\n")
}

private let chromeGpu = (pid: UInt32(4160), name: "com.android.chrome:privileged_process0", uid: "u0a126", label: "prcl")

private func gpuProcess(act: String = "client") -> (pid: UInt32, name: String, uid: String, label: String, act: String) {
    (chromeGpu.pid, chromeGpu.name, chromeGpu.uid, chromeGpu.label, act)
}

/// The comm the kernel gives that process: the last 15 bytes of its name.
private let chromeGpuCommand = "ileged_process0"

private func command(of name: String) -> String { String(name.suffix(15)) }

/// `command(of:)` where a closure's own `command` hides it.
private func kernelCommand(of name: String) -> String { command(of: name) }

/// One process as `ServiceHosts.command` prints it: its record, its line of the
/// importance section, and the line that names where its importance comes from.
private func hostsText(
    pid: UInt32, name: String, uid: String, types: String = "0x200", flagged: Bool? = nil,
    source: String? = "4100:com.android.chrome/u0a126"
) -> String {
    var lines = [
        "  *APP* UID 10126 ProcessRecord{4a1c2d3 \(pid):\(name)/\(uid)}",
        "    currentHostingComponentTypes=\(types) historicalHostingComponentTypes=0x220",
    ]
    if let flagged { lines.append("    mHasForegroundServices=\(flagged) forcingToImportant=null") }
    lines.append("    Proc #24: prcp     F/ /FGS  ---NFUATI  t: 0 \(pid):\(name)/\(uid) (service)")
    if let source { lines.append("        com.android.chrome/.Service<=Proc{\(source)}") }
    return lines.joined(separator: "\n")
}

/// Chrome's GPU process while the browser plays, as the phone's own
/// `dumpsys activity lru` printed it (the browser's own process and its
/// sandboxed renderer are "FGS" too).
private let chromeGpuForegroundLine =
    "  #24: prcp     FGS  ---NFUATI 2317:com.android.chrome:privileged_process0/u0a128 act:client"

/// What the guest prints of that process in the services' records. INFERRED
/// from the records of other bound services (a hosting type 0x200, no
/// foreground-services line, an importance that comes from the browser's own
/// process of the same uid); the phone stay confirms it.
private let chromeGpuForegroundHosts = hostsText(
    pid: 2317, name: "com.android.chrome:privileged_process0", uid: "u0a128",
    source: "2256:com.android.chrome/u0a128")

private func playerLine(pid: UInt32, state: String, uid: UInt32 = 10129) -> String {
    "  AudioPlaybackConfiguration piid:71 deviceIds:[] type:android.media.AudioTrack u/pid:\(uid)/\(pid) state:\(state) attr:AudioAttributes: usage=USAGE_MEDIA content=CONTENT_TYPE_MUSIC flags=0x0 tags= bundle=null sessionId:0 mutedState:none"
}

/// What the command's filter keeps of the audio service's dump: the line that
/// names the playback monitor, and the player lines it lists.
private func audioDump(_ players: [String]) -> String {
    (["## PlaybackActivityMonitor", "  players:"] + players).joined(separator: "\n")
}

private func freezeReply(_ pid: UInt32) -> GuestShellOutput {
    GuestShellOutput(text: "Freezing process com.example (\(pid)) sticky=true\n", exitCode: 0)
}

private func unfreezeReply(_ pid: UInt32) -> GuestShellOutput {
    GuestShellOutput(text: "Unfreezing process com.example (\(pid)) sticky=false\n", exitCode: 0)
}

private struct ShellFailure: Error {}

/// A guest shell that answers from a script and keeps every command it was
/// given, in order. A command can be held until a test lets it go.
private final class ScriptedShell: GuestShell, @unchecked Sendable {
    typealias Script = @Sendable (_ command: String, _ nth: Int) throws -> GuestShellOutput

    private let lock = NSLock()
    private var history: [String] = []
    private var gates: [String: AsyncGate] = [:]
    private var script: Script = { _, _ in GuestShellOutput(text: "", exitCode: 0) }

    var commands: [String] { lock.withLock { history } }
    func count(of command: String) -> Int { commands.filter { $0 == command }.count }

    func answer(_ script: @escaping Script) { lock.withLock { self.script = script } }
    func hold(_ command: String) -> AsyncGate {
        let gate = AsyncGate()
        lock.withLock { gates[command] = gate }
        return gate
    }

    func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
        let (nth, gate, script) = lock.withLock { () -> (Int, AsyncGate?, Script) in
            history.append(command)
            return (history.filter { $0 == command }.count - 1, gates[command], self.script)
        }
        if let gate { await gate.pass() }
        return try script(command, nth)
    }
}

/// Holds a caller until a test opens it, and tells a test that one has come.
private actor AsyncGate {
    private var isOpen = false
    private var arrivals = 0
    private var waiting: [CheckedContinuation<Void, Never>] = []
    private var watching: [CheckedContinuation<Void, Never>] = []

    func pass() async {
        arrivals += 1
        for continuation in watching { continuation.resume() }
        watching = []
        if isOpen { return }
        await withCheckedContinuation { waiting.append($0) }
    }

    /// Returns once a caller has come to the gate, with no clock.
    func callerHasCome() async {
        if arrivals > 0 { return }
        await withCheckedContinuation { watching.append($0) }
    }

    func open() {
        isOpen = true
        for continuation in waiting { continuation.resume() }
        waiting = []
    }
}

private final class WaiterBox: @unchecked Sendable {
    private let lock = NSLock()
    private var current: GPUWaiterReading? = GPUWaiterReading(held: true, waiters: [])
    private var reads = 0
    var readCount: Int { lock.withLock { reads } }
    var reading: GPUWaiterReading? {
        get { lock.withLock { current } }
        set { lock.withLock { current = newValue } }
    }
    func read() -> GPUWaiterReading? { lock.withLock { reads += 1; return current } }
}

/// A session over a scripted shell, with the listings every row needs.
private final class Harness: @unchecked Sendable {
    let shell = ScriptedShell()
    let waiters = WaiterBox()
    let session: HeldGPUFreezeSession
    private let lock = NSLock()
    private var logLines: [String] = []
    var lines: [String] { lock.withLock { logLines } }
    let canAsk = AskBox()

    init(processes: [(pid: UInt32, name: String, uid: String, label: String, act: String)] = [gpuProcess()],
         playing: [UInt32] = [], state: String = "TRNB", states: [UInt32: String] = [:], hosts: String = "") {
        let box = waiters
        let canAsk = canAsk
        let sink = LogSink()
        session = HeldGPUFreezeSession(
            shell: shell, readWaiters: { box.read() }, guestCanBeAsked: { canAsk.value },
            wait: { _ in try? await Task.sleep(for: .milliseconds(20)) }, log: { sink.add($0) })
        self.sink = sink
        shell.answer(Self.script(processes: processes, playing: playing, state: state, states: states, hosts: hosts))
    }

    private let sink: LogSink
    var logged: [String] { sink.lines }
    /// Whether a line with `text` was logged. The wait is the signal; the
    /// minute only ends a test that would otherwise wait for ever.
    func logLine(containing text: String) async -> Bool {
        await withTaskGroup(of: Bool.self) { group in
            group.addTask { [sink] in
                await sink.line(containing: text)
                return !Task.isCancelled
            }
            group.addTask {
                try? await Task.sleep(for: .seconds(60))
                return false
            }
            let first = await group.next() ?? false
            group.cancelAll()
            return first
        }
    }

    static func script(
        processes: [(pid: UInt32, name: String, uid: String, label: String, act: String)], playing: [UInt32],
        state: String = "TRNB", states: [UInt32: String] = [:], hosts: String = ""
    ) -> ScriptedShell.Script {
        let listing = lruText(processes, state: state, states: states)
        let players = audioDump(playing.map { playerLine(pid: $0, state: "started") })
        return { command, _ in
            if command == AndroidProcessList.command { return GuestShellOutput(text: listing, exitCode: 0) }
            if command == ServiceHosts.command {
                // The filter's status: 1 when it kept no line.
                return GuestShellOutput(text: hosts, exitCode: hosts.isEmpty ? 1 : 0)
            }
            if command == AudioPlaybackList.command { return GuestShellOutput(text: players, exitCode: 0) }
            if command.hasPrefix("cat /proc/"), command.hasSuffix("/comm"),
                let pid = UInt32(command.dropFirst("cat /proc/".count).dropLast("/comm".count))
            {
                if let process = processes.first(where: { $0.pid == pid }) {
                    return GuestShellOutput(text: kernelCommand(of: process.name) + "\n", exitCode: 0)
                }
                return GuestShellOutput(text: "cat: /proc/\(pid)/comm: No such file or directory\n", exitCode: 1)
            }
            if command.hasPrefix("am freeze --sticky "), let pid = UInt32(command.dropFirst("am freeze --sticky ".count)) {
                return freezeReply(pid)
            }
            if command.hasPrefix("am unfreeze "), let pid = UInt32(command.dropFirst("am unfreeze ".count)) {
                return unfreezeReply(pid)
            }
            return GuestShellOutput(text: "", exitCode: 127)
        }
    }

    /// The hold begins and the runtime names `waiters`.
    func hold(_ waiters: [GPUWaiter]) {
        _ = session.openHold()
        self.waiters.reading = GPUWaiterReading(held: true, waiters: waiters)
    }

    /// The release, and the thaw it asks for.
    @discardableResult
    func thaw() async -> HeldGPUThaw {
        session.release()
        return await session.unfreeze()
    }

    var freezeCommands: [String] { shell.commands.filter { $0.hasPrefix("am freeze") } }
    var unfreezeCommands: [String] { shell.commands.filter { $0.hasPrefix("am unfreeze") } }
}

private final class LogSink: @unchecked Sendable {
    private let lock = NSLock()
    private var all: [String] = []
    private var waiting: [(id: Int, text: String, continuation: CheckedContinuation<Void, Never>)] = []
    private var nextID = 0
    var lines: [String] { lock.withLock { all } }

    func add(_ line: String) {
        let ready = lock.withLock { () -> [CheckedContinuation<Void, Never>] in
            all.append(line)
            let ready = waiting.filter { line.contains($0.text) }.map(\.continuation)
            waiting.removeAll { line.contains($0.text) }
            return ready
        }
        for continuation in ready { continuation.resume() }
    }

    /// Returns once a line that holds `text` was logged, with no clock; a
    /// wait that is cancelled returns at once (the caller bounds it).
    func line(containing text: String) async {
        let id = lock.withLock { () -> Int in nextID += 1; return nextID }
        await withTaskCancellationHandler {
            await withCheckedContinuation { continuation in
                let done = lock.withLock { () -> Bool in
                    if all.contains(where: { $0.contains(text) }) { return true }
                    waiting.append((id, text, continuation))
                    return false
                }
                if done { continuation.resume() }
            }
        } onCancel: {
            let entry = lock.withLock { () -> CheckedContinuation<Void, Never>? in
                guard let index = waiting.firstIndex(where: { $0.id == id }) else { return nil }
                return waiting.remove(at: index).continuation
            }
            entry?.resume()
        }
    }
}

private final class AskBox: @unchecked Sendable {
    private let lock = NSLock()
    private var answer = true
    var value: Bool {
        get { lock.withLock { answer } }
        set { lock.withLock { answer = newValue } }
    }
}

private let gpuWaiter = GPUWaiter(pid: chromeGpu.pid, command: chromeGpuCommand)

// MARK: The lists and the policy

struct HeldGPUFreezePolicyTests {
    /// Red: a parser that does not read the `act:` field leaves every process
    /// without activities, and a browser would be frozen.
    @Test func theProcessListSaysWhichProcessesHostActivities() {
        let text = """
              #30: fg       TOP  LCMNFUATI 1133:com.android.launcher3/u0a83 act:activities|recents
              #29: prcl     TRNB -------TI 4160:com.android.chrome:privileged_process0/u0a126 act:client
              #28: psvc     PER  LCMNFUATI 1385:com.android.providers.media.module/u0a99
              #21: cch  +15 CAC  --------- 2285:org.lineageos.jelly/u0a118 act:recents
              #17: cch      LAST --------- 2267:org.lineageos.etar/u0a74 act:recents|client
            """
        let processes = AndroidProcessList.parse(text)
        #expect(processes.map(\.pid) == [1133, 4160, 1385, 2285, 2267])
        #expect(processes[0].hostsActivities, "act:activities was not read")
        #expect(!processes[1].hostsActivities, "a client of an activity hosts none")
        #expect(!processes[2].hostsActivities, "a process with no act field hosts none")
        #expect(!processes[3].hostsActivities && !processes[4].hostsActivities, "recent tasks are not activities")
        #expect(processes[1].name == "com.android.chrome:privileged_process0" && processes[1].uid == "u0a126")
    }

    /// Red: the label of a persistent process or service not read as one.
    @Test func persistentProcessesAreTheOnesLabelledSo() {
        func process(_ label: String) -> AndroidProcess {
            AndroidProcess(pid: 1, name: "p", uid: "u0a1", label: label, state: "PER")
        }
        #expect(process("pers").isPersistent && process("psvc").isPersistent)
        for label in ["fg", "vis", "prcl", "cch", "prev", "home", "svc"] { #expect(!process(label).isPersistent, "\(label)") }
    }

    /// Red: a started player not found, or an idle or released one counted.
    @Test func theAudioListNamesTheProcessesWithAStartedPlayer() {
        let text = [
            "## PlaybackActivityMonitor",
            playerLine(pid: 4160, state: "started"),
            playerLine(pid: 5000, state: "idle"),
            playerLine(pid: 5100, state: "paused"),
            playerLine(pid: 5200, state: "released"),
            playerLine(pid: 5300, state: "started", uid: 1000),
            "not a player line u/pid:1/2 state:started",
            "",
        ].joined(separator: "\n")
        #expect(AudioPlaybackList.startedPlayers(text) == [4160, 5300])
        #expect(AudioPlaybackList.startedPlayers("## PlaybackActivityMonitor\n  players:\n") == [])
        #expect(AudioPlaybackList.command == "dumpsys audio | grep -E 'PlaybackActivityMonitor|AudioPlaybackConfiguration piid'")
    }

    /// Red: a dump that is not recognized is read as one with no player.
    @Test func anAudioDumpThatIsNotRecognizedNamesNoPlayers() {
        #expect(AudioPlaybackList.startedPlayers("") == nil, "an empty dump")
        #expect(AudioPlaybackList.startedPlayers(playerLine(pid: 4160, state: "started")) == nil, "no monitor named")
        let header = "## PlaybackActivityMonitor"
        let noOwner = "  AudioPlaybackConfiguration piid:9 deviceIds:[] type:android.media.AudioTrack state:started"
        #expect(AudioPlaybackList.startedPlayers([header, noOwner].joined(separator: "\n")) == nil, "a player with no owner")
        let noState = "  AudioPlaybackConfiguration piid:9 u/pid:10129/4160 playerState:active"
        #expect(AudioPlaybackList.startedPlayers([header, noState].joined(separator: "\n")) == nil, "a player with no state")
        let badOwner = "  AudioPlaybackConfiguration piid:9 u/pid:10129 state:started"
        #expect(AudioPlaybackList.startedPlayers([header, badOwner].joined(separator: "\n")) == nil, "an owner with no process")
    }

    /// Red: an `act:` field the parser does not know is read as no activity,
    /// and the process is frozen with the activity it may host.
    @Test func anActFieldTheParserDoesNotKnowIsNotNoActivity() {
        func process(_ act: String) -> AndroidProcess {
            AndroidProcessList.parse(lruText([gpuProcess(act: act)])).first { $0.pid == 4160 }!
        }
        for known in ["", "client", "recents", "recents|client", "activities", "activities|recents", "treated"] {
            #expect(!process(known).activitiesUnknown, "act:\(known) is a field the guest prints")
        }
        for odd in ["gui", "activity", "client|surprise", "ACTIVITIES", "windows"] {
            #expect(process(odd).activitiesUnknown, "act:\(odd) was taken for a known field")
        }
        let bare = AndroidProcessList.parse("  #12: prcl TRNB -------TI 4160:com.example/u0a126 act:")
        #expect(bare.first?.activitiesUnknown == true, "an empty act: field was taken for none")
        #expect(verdict(processes: [gpuProcess(act: "surprise")]) == .refuse(.activitiesUnknown))
        #expect(verdict(processes: [gpuProcess(act: "client")]) == .freeze)
    }

    /// Red: a process that runs a foreground service of its own, or whose
    /// foreground comes from another app's or the system's, is frozen with its
    /// notification up and its work stopped; so is one whose record the guest
    /// did not give. The lines are the guest's own as `dumpsys activity lru`
    /// prints them for Android's extension services and for the music player's
    /// service; their records are shaped after the guest's.
    @Test func aForegroundServiceIsNeverFrozen() throws {
        let lines = [
            (
                "  #21: vis      BFGS ---NFUATI 2139:android.ext.services/u0a115", "android.ext.services",
                hostsText(
                    pid: 2139, name: "android.ext.services", uid: "u0a115", types: "0x200", source: "585:system/1000"),
                HeldGPUFreezePolicy.Refusal.foregroundThroughAnother
            ),
            (
                "  #36: fg   +50 FGS  ---NFUATI 2222:org.lineageos.twelve/u0a84", "org.lineageos.twelve",
                hostsText(
                    pid: 2222, name: "org.lineageos.twelve", uid: "u0a84", types: "0x100", flagged: true,
                    source: "2230:org.lineageos.twelve/u0a84"),
                HeldGPUFreezePolicy.Refusal.foregroundService
            ),
        ]
        for (line, name, dump, refusal) in lines {
            let processes = AndroidProcessList.parse(line)
            let process = try #require(processes.first)
            #expect(process.isForegroundService, "\(line)")
            let waiter = GPUWaiter(pid: process.pid, command: command(of: name))
            let hosts = ServiceHosts.parse(dump)
            #expect(
                HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: [], hosts: hosts) == .refuse(refusal),
                "\(line)")
            // No records, or none for the process: nothing says the foreground
            // is not its own.
            #expect(
                HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: [], hosts: nil)
                    == .refuse(.foregroundService), "\(line) with no records")
        }
        // Every other state the guest lists stays eligible, whatever its
        // label: only these two states say a foreground service is involved.
        for label in ["fg", "vis", "prcp", "prcl", "cch", "svc"] {
            for state in ["TOP", "BTOP", "IMPF", "IMPB", "TRNB", "SVC", "RCVR", "HEAVY", "BACK", "LAST", "CAC", "CACC", "CEM", "HOME", "PER"] {
                let line = "  #12: \(label)      \(state) ---------- 4160:com.android.chrome:privileged_process0/u0a126 act:client"
                let processes = AndroidProcessList.parse(line)
                #expect(processes.first?.isForegroundService == false, "\(label) \(state)")
                let verdict = HeldGPUFreezePolicy.verdict(for: gpuWaiter, processes: processes, playing: [])
                #expect(verdict == .freeze, "a service process labelled \(label) in state \(state): \(verdict)")
                #expect(!HeldGPUFreezePolicy.needsServiceHosts(for: gpuWaiter, processes: processes, playing: []))
            }
        }
    }

    /// Red: Chrome's GPU process, foreground only because the browser's own
    /// service binds it, is refused with the browser's foreground service, or
    /// frozen without the records that say so.
    @Test func aGpuProcessThatIsForegroundOnlyThroughItsBrowserIsFrozen() throws {
        let waiter = GPUWaiter(pid: 2317, command: chromeGpuCommand)
        for line in [chromeGpuForegroundLine, chromeGpuForegroundLine.replacingOccurrences(of: "FGS", with: "BFGS")] {
            let processes = AndroidProcessList.parse(line)
            #expect(HeldGPUFreezePolicy.needsServiceHosts(for: waiter, processes: processes, playing: []))
            let hosts = ServiceHosts.parse(chromeGpuForegroundHosts)
            #expect(HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: [], hosts: hosts) == .freeze, "\(line)")
            #expect(
                HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: [], hosts: nil) == .refuse(.foregroundService),
                "frozen without the records: \(line)")
        }
    }

    /// Red: a process with a foreground service of its own is frozen because
    /// its importance comes from its own app: either marker refuses it.
    @Test func aProcessWithItsOwnForegroundServiceIsRefusedByEitherMarker() throws {
        let line = "  #11: prcp     FGS  ---NFU-TI 1773:org.lineageos.etar/u0a77"
        let processes = AndroidProcessList.parse(line)
        let waiter = GPUWaiter(pid: 1773, command: command(of: "org.lineageos.etar"))
        func verdict(_ types: String, flagged: Bool?) -> HeldGPUFreezePolicy.Verdict {
            let dump = hostsText(
                pid: 1773, name: "org.lineageos.etar", uid: "u0a77", types: types, flagged: flagged,
                source: "1800:org.lineageos.etar/u0a77")
            return HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: [], hosts: ServiceHosts.parse(dump))
        }
        #expect(verdict("0x100", flagged: nil) == .refuse(.foregroundService), "the hosting bit alone")
        #expect(verdict("0x200", flagged: true) == .refuse(.foregroundService), "the foreground-services line alone")
        #expect(verdict("0x300", flagged: true) == .refuse(.foregroundService), "both")
        // Neither marker, and an importance from its own app: frozen.
        #expect(verdict("0x200", flagged: false) == .freeze)
        #expect(verdict("0x200", flagged: nil) == .freeze)
    }

    /// Red: an importance that comes from the system, from another app, from
    /// nothing the records name or from the process itself is taken for the
    /// app's own.
    @Test func aForegroundThatDoesNotComeFromItsOwnAppIsRefused() throws {
        let processes = AndroidProcessList.parse(chromeGpuForegroundLine)
        let waiter = GPUWaiter(pid: 2317, command: chromeGpuCommand)
        func verdict(source: String?) -> HeldGPUFreezePolicy.Verdict {
            let dump = hostsText(
                pid: 2317, name: "com.android.chrome:privileged_process0", uid: "u0a128", source: source)
            return HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: [], hosts: ServiceHosts.parse(dump))
        }
        #expect(verdict(source: "585:system/1000") == .refuse(.foregroundThroughAnother), "the system's process")
        #expect(verdict(source: "2300:com.example.other/u0a77") == .refuse(.foregroundThroughAnother), "another app's process")
        #expect(verdict(source: nil) == .refuse(.foregroundService), "no source line")
        #expect(verdict(source: "2317:com.android.chrome:privileged_process0/u0a128") == .refuse(.foregroundService), "the process itself")
        #expect(verdict(source: "2256:com.android.chrome/u0a128") == .freeze, "the app's own other process")
        // The records of other processes only, or none the parser knows.
        let others = ServiceHosts.parse(hostsText(pid: 2300, name: "com.example.other", uid: "u0a77"))
        #expect(
            HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: [], hosts: others) == .refuse(.foregroundService),
            "a record the guest did not give")
        #expect(
            HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: [], hosts: [:]) == .refuse(.foregroundService))
    }

    /// Red: a process whose foreground comes from another package of the same
    /// uid (two apps that share one) is taken for its own app's, or a name
    /// that has no package part is.
    @Test func aSourceOfAnotherPackageWithTheSameUidIsRefused() throws {
        let processes = AndroidProcessList.parse(chromeGpuForegroundLine)
        let waiter = GPUWaiter(pid: 2317, command: chromeGpuCommand)
        func verdict(source: String) -> HeldGPUFreezePolicy.Verdict {
            let dump = hostsText(
                pid: 2317, name: "com.android.chrome:privileged_process0", uid: "u0a128", source: source)
            return HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: [], hosts: ServiceHosts.parse(dump))
        }
        #expect(verdict(source: "2256:com.android.chrome/u0a128") == .freeze, "the browser, as on the phone")
        #expect(verdict(source: "2301:com.android.chrome:other_process/u0a128") == .freeze, "another process of the same package")
        #expect(verdict(source: "2300:com.example.signed/u0a128") == .refuse(.foregroundThroughAnother), "another package, the same uid")
        #expect(verdict(source: "2300:com.android.chromium/u0a128") == .refuse(.foregroundThroughAnother), "a package that starts like it")
        #expect(verdict(source: "2300::helper/u0a128") == .refuse(.foregroundService), "a source name with no package part")
        // A waiter whose own name has none.
        let nameless = AndroidProcess(pid: 2317, name: ":privileged_process0", uid: "u0a128", label: "prcp", state: "FGS")
        let hosts = ServiceHosts.parse(chromeGpuForegroundHosts)
        #expect(
            HeldGPUFreezePolicy.verdict(for: waiter, processes: [nameless], playing: [], hosts: hosts) == .refuse(.foregroundService),
            "a waiter name with no package part")
    }

    /// Red: a foreground service is freed of the other conditions: sound, the
    /// activities of its own, or a pid that is another process now.
    @Test func theOtherRulesStillRefuseAForegroundService() throws {
        let waiter = GPUWaiter(pid: 2317, command: chromeGpuCommand)
        let hosts = ServiceHosts.parse(chromeGpuForegroundHosts)
        let activities = AndroidProcessList.parse(
            chromeGpuForegroundLine.replacingOccurrences(of: "act:client", with: "act:activities|recents"))
        #expect(
            HeldGPUFreezePolicy.verdict(for: waiter, processes: activities, playing: [], hosts: hosts) == .refuse(.hostsActivities))
        #expect(!HeldGPUFreezePolicy.needsServiceHosts(for: waiter, processes: activities, playing: []), "read for a refused process")
        let processes = AndroidProcessList.parse(chromeGpuForegroundLine)
        #expect(
            HeldGPUFreezePolicy.verdict(for: waiter, processes: processes, playing: [2317], hosts: hosts) == .refuse(.playsSound))
        #expect(!HeldGPUFreezePolicy.needsServiceHosts(for: waiter, processes: processes, playing: [2317]))
        let reused = GPUWaiter(pid: 2317, command: "other.process")
        #expect(
            HeldGPUFreezePolicy.verdict(for: reused, processes: processes, playing: [], hosts: hosts) == .refuse(.anotherProcess))
        #expect(!HeldGPUFreezePolicy.needsServiceHosts(for: reused, processes: processes, playing: []))
    }

    /// Red: a pid the guest reused (another name) frozen, or a name compared
    /// in full or not at all.
    @Test func aCommandMatchesTheLastFifteenBytesOfTheProcessName() {
        #expect(HeldGPUFreezePolicy.commandMatches(command: "ileged_process0", processName: "com.android.chrome:privileged_process0"))
        #expect(HeldGPUFreezePolicy.commandMatches(command: "droid.launcher3", processName: "com.android.launcher3"))
        #expect(HeldGPUFreezePolicy.commandMatches(command: "system", processName: "system"))
        #expect(!HeldGPUFreezePolicy.commandMatches(command: "other.process", processName: "com.android.chrome:privileged_process0"))
        #expect(!HeldGPUFreezePolicy.commandMatches(command: "process0", processName: "com.android.chrome:privileged_process0"), "a part of the tail named the process")
        #expect(!HeldGPUFreezePolicy.commandMatches(command: "", processName: "system"), "an empty command named a process")
        #expect(!HeldGPUFreezePolicy.commandMatches(command: "sixteen-bytes-ab", processName: "sixteen-bytes-ab"), "a command longer than the kernel keeps named a process")
    }

    private func verdict(
        _ waiter: GPUWaiter = gpuWaiter,
        processes: [(pid: UInt32, name: String, uid: String, label: String, act: String)] = [gpuProcess()],
        playing: Set<UInt32> = []
    ) -> HeldGPUFreezePolicy.Verdict {
        HeldGPUFreezePolicy.verdict(for: waiter, processes: AndroidProcessList.parse(lruText(processes)), playing: playing)
    }

    @Test func aWaiterThatPassesEveryRuleIsFrozen() {
        #expect(verdict() == .freeze)
    }

    /// Red: the rule removed, the waiter is frozen.
    @Test func eachRuleRefusesOnItsOwn() {
        #expect(verdict(processes: []) == .refuse(.notListed), "a process the list lacks")
        #expect(verdict(GPUWaiter(pid: 4160, command: "other.process")) == .refuse(.anotherProcess), "a reused pid")
        #expect(verdict(GPUWaiter(pid: 4160, command: "system"), processes: [(4160, "system", "1000", "prcl", "")]) == .refuse(.notAnApp), "a system uid")
        #expect(verdict(processes: [gpuProcess(label: "pers")]) == .refuse(.persistent), "a persistent process")
        #expect(verdict(processes: [gpuProcess(label: "psvc")]) == .refuse(.persistent), "a persistent service")
        #expect(verdict(processes: [gpuProcess(act: "activities|recents")]) == .refuse(.hostsActivities), "a process with activities")
        #expect(verdict(playing: [4160]) == .refuse(.playsSound), "a process with a started player")
        #expect(verdict(playing: [4161]) == .freeze, "another process's player")
    }

    @Test func theLimitsAreTheNamedConstants() {
        #expect(HeldGPUFreezePolicy.freezesPerHold == 8)
        #expect(HeldGPUFreezePolicy.unfreezeAttempts == 3)
        #expect(HeldGPUFreezePolicy.readInterval == .seconds(1))
    }

    /// Red: a command built from the guest's text instead of an integer.
    @Test func theCommandsAreMadeOfTheNumberAlone() {
        #expect(HeldGPUFreezePolicy.freezeCommand(pid: 4160) == "am freeze --sticky 4160")
        #expect(HeldGPUFreezePolicy.unfreezeCommand(pid: 4160) == "am unfreeze 4160")
        #expect(HeldGPUFreezePolicy.freezeCommand(pid: UInt32.max) == "am freeze --sticky 4294967295")
    }

    @Test func androidsAnswersConfirmOnlyWhatTheyName() {
        let frozen = GuestShellOutput(text: "Freezing process com.android.chrome:privileged_process0 (4160) sticky=true\n", exitCode: 0)
        let thawed = GuestShellOutput(text: "Unfreezing process com.android.chrome:privileged_process0 (4160) sticky=false\n", exitCode: 0)
        #expect(HeldGPUFreezePolicy.freezeConfirmed(frozen) && !HeldGPUFreezePolicy.freezeConfirmed(thawed))
        #expect(HeldGPUFreezePolicy.unfreezeConfirmed(thawed) && !HeldGPUFreezePolicy.unfreezeConfirmed(frozen))
        #expect(!HeldGPUFreezePolicy.freezeConfirmed(GuestShellOutput(text: "Freezing process x (1)", exitCode: 1)))
        #expect(!HeldGPUFreezePolicy.freezeConfirmed(GuestShellOutput(text: "Error: no such process", exitCode: 0)))
        #expect(!HeldGPUFreezePolicy.unfreezeConfirmed(GuestShellOutput(text: "", exitCode: nil)))
    }
}

private func gpuProcess(label: String) -> (pid: UInt32, name: String, uid: String, label: String, act: String) {
    (chromeGpu.pid, chromeGpu.name, chromeGpu.uid, label, "client")
}

// MARK: The session

struct HeldGPUFreezeSessionTests {
    /// Red: the freeze not issued, or issued with anything but the number.
    @Test func aWaiterThatPassesIsFrozenWithTheExactCommands() async {
        let harness = Harness()
        harness.hold([gpuWaiter])
        await harness.session.tick()
        #expect(harness.shell.commands == [
            "dumpsys activity lru", AudioPlaybackList.command, "cat /proc/4160/comm",
            "am freeze --sticky 4160",
        ])
        #expect(await harness.session.frozenPids == [4160])
        #expect(await harness.session.counts.freezes == 1 && harness.session.mayHaveFrozen)
        #expect(harness.logged.count == 1)
    }

    /// Red: a hostile name reaches a command or a log line.
    @Test func whatTheGuestCalledAProcessIsNeverPartOfACommandOrALine() async {
        let hostile = "x;reboot'$(id)"
        let name = "com.example:" + hostile
        let harness = Harness(processes: [(4160, name, "u0a126", "prcl", "client")])
        harness.hold([GPUWaiter(pid: 4160, command: command(of: name))])
        await harness.session.tick()
        let allowed = Set([
            "dumpsys activity lru", AudioPlaybackList.command, "cat /proc/4160/comm",
            "am freeze --sticky 4160",
        ])
        #expect(Set(harness.shell.commands).isSubset(of: allowed))
        #expect(harness.shell.commands.contains("am freeze --sticky 4160"))
        for line in harness.logged { #expect(!line.contains("reboot") && !line.contains("com.example")) }
    }

    /// Red: a shell command or a read in a hold nobody waits in.
    @Test func nobodyWaitingAskedNothingOfTheGuest() async {
        let harness = Harness()
        harness.hold([])
        await harness.session.tick()
        harness.waiters.reading = GPUWaiterReading(held: false, waiters: [gpuWaiter])
        await harness.session.tick()
        harness.waiters.reading = nil
        await harness.session.tick()
        #expect(harness.shell.commands.isEmpty)
        #expect(await harness.session.frozenPids.isEmpty)
    }

    /// Red: the listings asked again for a waiter that was decided.
    @Test func aWaiterIsDecidedOnceInAHold() async {
        let harness = Harness()
        harness.hold([gpuWaiter, GPUWaiter(pid: 4200, command: "sh")])
        await harness.session.tick()
        let first = harness.shell.commands.count
        #expect(await harness.session.counts.refusals == 1, "the waiter the list lacks was not refused")
        await harness.session.tick()
        await harness.session.tick()
        #expect(harness.shell.commands.count == first, "a decided waiter was asked about again")
    }

    /// Red: no cap, nine or more freezes.
    @Test func aHoldFreezesNoMoreThanEight() async {
        let pids = (0..<10).map { UInt32(5000 + $0) }
        let harness = Harness(processes: pids.map { ($0, "com.example.p\($0)", "u0a1", "cch", "") })
        harness.hold(pids.map { GPUWaiter(pid: $0, command: command(of: "com.example.p\($0)")) })
        await harness.session.tick()
        #expect(harness.freezeCommands.count == HeldGPUFreezePolicy.freezesPerHold)
        #expect(await harness.session.frozenPids.count == 8)
        #expect(await harness.session.counts.refusals == 2)
        // The next hold has eight of its own, and what is frozen stays so.
        await harness.thaw()
        harness.hold(pids.map { GPUWaiter(pid: $0, command: command(of: "com.example.p\($0)")) })
        await harness.session.tick()
        #expect(harness.freezeCommands.count == 8 + 8)
    }

    /// Red: a listing that failed is taken as a decision, or a freeze follows a
    /// listing that failed.
    @Test func aListingThatFailsLeavesTheWaiterForTheNextReading() async {
        let harness = Harness()
        let good = Harness.script(processes: [gpuProcess()], playing: [])
        harness.shell.answer { command, nth in
            if command == AndroidProcessList.command, nth == 0 { return GuestShellOutput(text: "", exitCode: 255) }
            return try good(command, nth)
        }
        harness.hold([gpuWaiter])
        await harness.session.tick()
        #expect(harness.freezeCommands.isEmpty && harness.shell.count(of: AudioPlaybackList.command) == 0)
        await harness.session.tick()
        #expect(harness.freezeCommands == ["am freeze --sticky 4160"])
        // The audio listing that throws is the same.
        let throwing = Harness()
        throwing.shell.answer { command, _ in
            if command == AudioPlaybackList.command { throw ShellFailure() }
            return GuestShellOutput(text: lruText([gpuProcess()]), exitCode: 0)
        }
        throwing.hold([gpuWaiter])
        await throwing.session.tick()
        #expect(throwing.freezeCommands.isEmpty)
    }

    /// Red: a pid the guest reused, a browser, a player, the system's: frozen.
    @Test func theSessionFreezesOnlyWhatThePolicyAllows() async {
        let processes = [
            gpuProcess(),
            (UInt32(4170), "org.lineageos.jelly", "u0a118", "cch", "activities|recents"),
            (UInt32(4180), "com.example.player", "u0a119", "cch", ""),
            (UInt32(4190), "com.android.systemui", "1000", "pers", ""),
        ]
        let harness = Harness(processes: processes, playing: [4180])
        harness.hold([
            GPUWaiter(pid: 4160, command: "other.process"),
            GPUWaiter(pid: 4170, command: command(of: "org.lineageos.jelly")),
            GPUWaiter(pid: 4180, command: command(of: "com.example.player")),
            GPUWaiter(pid: 4190, command: command(of: "com.android.systemui")),
        ])
        await harness.session.tick()
        #expect(harness.freezeCommands.isEmpty)
        #expect(await harness.session.counts.refusals == 4)
    }

    /// Red: a freeze that failed, or was not confirmed, is forgotten and the
    /// process is left frozen.
    @Test func aFreezeThatIsNotConfirmedCountsAsFrozenForTheThaw() async {
        let harness = Harness()
        let good = Harness.script(processes: [gpuProcess()], playing: [])
        harness.shell.answer { command, nth in
            if command.hasPrefix("am freeze") { throw ShellFailure() }
            return try good(command, nth)
        }
        harness.hold([gpuWaiter])
        await harness.session.tick()
        #expect(await harness.session.frozenPids == [4160])
        #expect(await harness.session.counts.unconfirmedFreezes == 1 && harness.session.mayHaveFrozen)
        harness.shell.answer(good)
        let thaw = await harness.thaw()
        #expect(harness.unfreezeCommands == ["am unfreeze 4160"] && thaw.thawed == 1)
        #expect(await harness.session.frozenPids.isEmpty && !harness.session.mayHaveFrozen)
    }

    /// Red: the release thaws a refused process, misses a frozen one, or
    /// thaws before it ends the hold.
    @Test func theReleaseThawsExactlyWhatWasFrozen() async {
        let processes = [
            gpuProcess(),
            (UInt32(4170), "com.example.two", "u0a119", "cch", ""),
            (UInt32(4180), "org.lineageos.jelly", "u0a118", "cch", "activities"),
        ]
        let harness = Harness(processes: processes)
        harness.hold([
            gpuWaiter, GPUWaiter(pid: 4170, command: "com.example.two"),
            GPUWaiter(pid: 4180, command: command(of: "org.lineageos.jelly")),
        ])
        await harness.session.tick()
        #expect(harness.freezeCommands == ["am freeze --sticky 4160", "am freeze --sticky 4170"])
        let thaw = await harness.thaw()
        #expect(harness.unfreezeCommands == ["am unfreeze 4160", "am unfreeze 4170"])
        #expect(thaw == HeldGPUThaw(thawed: 2, unconfirmed: 0, retries: 0))
        #expect(await harness.session.frozenPids.isEmpty && !harness.session.mayHaveFrozen)
        // The hold is over: a reading after the release freezes nothing.
        await harness.session.tick()
        #expect(harness.freezeCommands.count == 2)
        // Nothing frozen, nothing to say to the guest.
        let before = harness.shell.commands.count
        await harness.thaw()
        #expect(harness.shell.commands.count == before)
    }

    /// Red: one try only, more than three, or a process that stays frozen
    /// forgotten; and no retry at a later release.
    @Test func aThawIsTriedThreeTimesAndTheProcessThatStaysIsTriedAtTheNextRelease() async {
        let processes = [gpuProcess(), (UInt32(4170), "com.example.two", "u0a119", "cch", "")]
        let harness = Harness(processes: processes)
        let good = Harness.script(processes: processes, playing: [])
        harness.shell.answer { command, nth in
            // 4160 answers on its third try, 4170 not until its fourth.
            if command == "am unfreeze 4160", nth < 2 { return GuestShellOutput(text: "", exitCode: 1) }
            if command == "am unfreeze 4170", nth < 3 { throw ShellFailure() }
            return try good(command, nth)
        }
        harness.hold([gpuWaiter, GPUWaiter(pid: 4170, command: "com.example.two")])
        await harness.session.tick()
        let first = await harness.thaw()
        #expect(harness.shell.count(of: "am unfreeze 4160") == 3 && harness.shell.count(of: "am unfreeze 4170") == 3)
        #expect(first == HeldGPUThaw(thawed: 1, unconfirmed: 1, retries: 4))
        #expect(await harness.session.frozenPids == [4170] && harness.session.mayHaveFrozen)
        #expect(await harness.session.counts.unfreezeFailures == 1)
        // The later return of the same run: only the process that stayed.
        let later = await harness.thaw()
        #expect(harness.shell.count(of: "am unfreeze 4160") == 3, "a thawed process was thawed again")
        #expect(harness.shell.count(of: "am unfreeze 4170") == 4)
        #expect(later == HeldGPUThaw(thawed: 1, unconfirmed: 0, retries: 0))
        #expect(await harness.session.frozenPids.isEmpty)
    }

    /// Red: a thaw that does not wait for the freeze in flight leaves that
    /// process frozen after the release.
    @Test func aFreezeInFlightAtTheReleaseIsThawedAfterIt() async {
        let harness = Harness()
        let gate = harness.shell.hold("am freeze --sticky 4160")
        harness.hold([gpuWaiter])
        let reading = Task { await harness.session.tick() }
        // The shell records a command before it holds it.
        await gate.callerHasCome()
        #expect(harness.shell.commands.contains("am freeze --sticky 4160"))
        // The release comes while the command waits: the hold ends first, as
        // the application does, and the thaw is asked for.
        harness.session.endHold()
        #expect(harness.session.mayHaveFrozen, "the freeze in flight was not marked before the release looked")
        let thawing = Task { await harness.thaw() }
        try? await Task.sleep(for: .milliseconds(50))
        #expect(harness.unfreezeCommands.isEmpty, "the thaw did not wait for the freeze")
        await gate.open()
        await reading.value
        let thaw = await thawing.value
        #expect(harness.unfreezeCommands == ["am unfreeze 4160"] && thaw.thawed == 1)
        #expect(await harness.session.frozenPids.isEmpty)
    }

    /// Red: a freeze that begins after the hold ended.
    @Test func noFreezeBeginsOnceTheHoldEnded() async {
        let harness = Harness()
        harness.hold([gpuWaiter])
        harness.session.endHold()
        await harness.session.tick()
        #expect(harness.shell.commands.isEmpty && !harness.session.mayHaveFrozen)
        // A reading of an earlier hold does not freeze in the one that follows.
        let first = harness.session.openHold()
        _ = harness.session.openHold()
        await harness.session.tick(generation: first)
        #expect(harness.shell.commands.isEmpty)
    }

    /// Red: a freeze that begins after the release, though the release came
    /// while an earlier freeze of the same reading was being issued.
    @Test func aHoldThatEndsBetweenTwoFreezesFreezesNoMore() async {
        let processes = [gpuProcess(), (UInt32(4170), "com.example.two", "u0a119", "cch", "")]
        let harness = Harness(processes: processes)
        let good = Harness.script(processes: processes, playing: [])
        let session = harness.session
        harness.shell.answer { command, nth in
            // The release arrives while the first process is being frozen.
            if command == "am freeze --sticky 4160" { session.release() }
            return try good(command, nth)
        }
        harness.hold([gpuWaiter, GPUWaiter(pid: 4170, command: "com.example.two")])
        await session.tick()
        #expect(harness.freezeCommands == ["am freeze --sticky 4160"], "a freeze began after the hold ended")
        #expect(session.mayHaveFrozen, "the process frozen as the hold ended was not marked")
        let thaw = await session.unfreeze()
        #expect(harness.unfreezeCommands == ["am unfreeze 4160"] && thaw.thawed == 1)
    }

    /// Red: a release that lands in the middle of a tick leaves each remaining
    /// waiter of that tick a comm read (up to the command limit each) before
    /// the thaw can begin.
    @Test func aReleaseDuringATickSendsNoFurtherCommandOfThatTick() async {
        let processes = [
            gpuProcess(), (UInt32(4170), "com.example.two", "u0a119", "cch", ""),
            (UInt32(4180), "com.example.thr", "u0a120", "cch", ""),
        ]
        let waiting = [
            gpuWaiter, GPUWaiter(pid: 4170, command: "com.example.two"),
            GPUWaiter(pid: 4180, command: "com.example.thr"),
        ]
        // The release lands while the first process is frozen, and while its
        // identity is read: the tick ends at once in both.
        for landing in ["am freeze --sticky 4160", "cat /proc/4160/comm"] {
            let harness = Harness(processes: processes)
            let good = Harness.script(processes: processes, playing: [])
            let session = harness.session
            harness.shell.answer { command, nth in
                if command == landing { session.release() }
                return try good(command, nth)
            }
            harness.hold(waiting)
            await session.tick()
            #expect(
                harness.shell.commands.last == landing,
                "a command followed the release that landed at \(landing): \(harness.shell.commands)")
            let thaw = await session.unfreeze()
            #expect(thaw.thawed == (landing.hasPrefix("am freeze") ? 1 : 0), "\(landing): \(harness.shell.commands)")
        }
    }

    private func foregroundHarness(
        processes: [(pid: UInt32, name: String, uid: String, label: String, act: String)] = [gpuProcess()],
        playing: [UInt32] = [], states: [UInt32: String] = [4160: "FGS"], hosts: String? = nil
    ) -> Harness {
        let dump = hosts ?? hostsText(pid: 4160, name: chromeGpu.name, uid: chromeGpu.uid)
        return Harness(processes: processes, playing: playing, states: states, hosts: dump)
    }

    /// Red: the services' records read at every tick, or not read for a
    /// foreground service, which is then frozen and thawed like any other.
    @Test func aTickWithAForegroundCandidateReadsTheServicesOnceAndFreezesIt() async {
        let harness = foregroundHarness()
        harness.hold([gpuWaiter])
        await harness.session.tick()
        #expect(harness.shell.count(of: ServiceHosts.command) == 1, "\(harness.shell.commands)")
        #expect(harness.freezeCommands == ["am freeze --sticky 4160"])
        // The waiter is decided: nothing is asked of the guest again.
        let asked = harness.shell.commands.count
        await harness.session.tick()
        await harness.session.tick()
        #expect(harness.shell.commands.count == asked, "a decided waiter was asked about again")
        let thaw = await harness.thaw()
        #expect(thaw.thawed == 1 && harness.unfreezeCommands == ["am unfreeze 4160"])
    }

    /// Red: the records read in a tick that has no foreground service to
    /// judge: none, or only waiters that another rule refuses first.
    @Test func noServicesAreReadWithoutAForegroundCandidate() async {
        let plain = Harness()
        plain.hold([gpuWaiter])
        await plain.session.tick()
        #expect(plain.shell.count(of: ServiceHosts.command) == 0 && plain.freezeCommands == ["am freeze --sticky 4160"])
        let activities = foregroundHarness(processes: [gpuProcess(act: "activities|recents")])
        activities.hold([gpuWaiter])
        await activities.session.tick()
        #expect(activities.shell.count(of: ServiceHosts.command) == 0 && activities.freezeCommands.isEmpty, "a process with activities")
        let sound = foregroundHarness(playing: [4160])
        sound.hold([gpuWaiter])
        await sound.session.tick()
        #expect(sound.shell.count(of: ServiceHosts.command) == 0 && sound.freezeCommands.isEmpty, "a process that plays")
    }

    /// Red: a read that failed decides the waiter, or is not read again.
    @Test func aServicesReadThatFailsIsReadAgainAtTheNextTick() async {
        for failure in [nil, GuestShellOutput(text: "", exitCode: 2)] {
            let harness = foregroundHarness()
            let good = Harness.script(
                processes: [gpuProcess()], playing: [], state: "TRNB", states: [4160: "FGS"],
                hosts: hostsText(pid: 4160, name: chromeGpu.name, uid: chromeGpu.uid))
            harness.shell.answer { command, nth in
                if command == ServiceHosts.command, nth == 0 {
                    if let failure { return failure }
                    throw ShellFailure()
                }
                return try good(command, nth)
            }
            harness.hold([gpuWaiter])
            await harness.session.tick()
            #expect(harness.freezeCommands.isEmpty, "frozen without the records")
            #expect(await harness.session.counts.refusals == 0, "a failed read decided the waiter")
            await harness.session.tick()
            #expect(harness.shell.count(of: ServiceHosts.command) == 2)
            #expect(harness.freezeCommands == ["am freeze --sticky 4160"], "the waiter was not frozen at the next tick")
        }
    }

    /// Red: a records read that failed takes the tick's other waiters with it,
    /// or decides the one that needed it.
    @Test func aFailedServicesReadSetsOnlyTheForegroundWaitersAside() async {
        let processes = [gpuProcess(), (UInt32(4170), "com.example.two", "u0a119", "cch", "")]
        let harness = foregroundHarness(processes: processes)
        let good = Harness.script(
            processes: processes, playing: [], state: "TRNB", states: [4160: "FGS"],
            hosts: hostsText(pid: 4160, name: chromeGpu.name, uid: chromeGpu.uid))
        harness.shell.answer { command, nth in
            if command == ServiceHosts.command, nth == 0 { throw ShellFailure() }
            return try good(command, nth)
        }
        harness.hold([gpuWaiter, GPUWaiter(pid: 4170, command: "com.example.two")])
        await harness.session.tick()
        #expect(harness.freezeCommands == ["am freeze --sticky 4170"], "the plain waiter waited for the failed read")
        #expect(await harness.session.counts.refusals == 0, "the failed read decided the foreground waiter")
        await harness.session.tick()
        #expect(harness.shell.count(of: ServiceHosts.command) == 2, "the foreground waiter was not read for again")
        #expect(harness.freezeCommands == ["am freeze --sticky 4170", "am freeze --sticky 4160"])
    }

    /// Red: a body printed with status 1 is read as records, though the
    /// command's filter ends with 1 only when it printed nothing.
    @Test func aServicesReadThatEndsWithOneAndPrintedSomethingIsNotRecognized() async {
        let harness = foregroundHarness()
        let good = Harness.script(
            processes: [gpuProcess()], playing: [], state: "TRNB", states: [4160: "FGS"],
            hosts: hostsText(pid: 4160, name: chromeGpu.name, uid: chromeGpu.uid))
        harness.shell.answer { command, nth in
            if command == ServiceHosts.command {
                let body = hostsText(pid: 4160, name: chromeGpu.name, uid: chromeGpu.uid)
                return GuestShellOutput(text: body, exitCode: 1)
            }
            return try good(command, nth)
        }
        harness.hold([gpuWaiter])
        await harness.session.tick()
        await harness.session.tick()
        #expect(harness.freezeCommands.isEmpty, "records printed with status 1 were taken")
        #expect(await harness.session.counts.refusals == 1)
        #expect(harness.shell.count(of: ServiceHosts.command) == 1, "the refused waiter was read for again")
    }

    /// Red: records that are not understood freeze the waiter, are read again
    /// for it, or take the waiters that need no records with them.
    @Test func aServicesReadThatIsNotUnderstoodRefusesTheForegroundWaitersForTheHold() async {
        let processes = [gpuProcess(), (UInt32(4170), "com.example.two", "u0a119", "cch", "")]
        let harness = foregroundHarness(processes: processes, hosts: "")
        harness.hold([gpuWaiter, GPUWaiter(pid: 4170, command: "com.example.two")])
        await harness.session.tick()
        #expect(harness.freezeCommands == ["am freeze --sticky 4170"], "the foreground waiter was frozen, or the other one was not")
        #expect(await harness.session.counts.refusals == 1)
        await harness.session.tick()
        await harness.session.tick()
        #expect(harness.shell.count(of: ServiceHosts.command) == 1, "the records were read again for a refused waiter")
        #expect(harness.freezeCommands == ["am freeze --sticky 4170"])
        #expect(harness.logged.contains { $0.contains("not in a format the policy knows (1)") }, "\(harness.logged)")
    }

    /// Red: a release that lands while the records are read leaves the tick
    /// to go on with the waiter: its comm is read, or it is frozen.
    @Test func aReleaseDuringTheServicesReadEndsTheTick() async {
        let harness = foregroundHarness()
        let gate = harness.shell.hold(ServiceHosts.command)
        harness.hold([gpuWaiter])
        let ticking = Task { await harness.session.tick() }
        await gate.callerHasCome()
        harness.session.release()
        await gate.open()
        await ticking.value
        #expect(harness.shell.commands.last == ServiceHosts.command, "a command followed the release: \(harness.shell.commands)")
        #expect(!harness.session.mayHaveFrozen)
    }

    /// Red: the log counts the two refusals of a foreground service as one.
    @Test func theLogTellsTheTwoForegroundRefusalsApart() async {
        let processes = [
            (UInt32(4170), "android.ext.services", "u0a115", "vis", ""),
            (UInt32(4180), "org.lineageos.twelve", "u0a84", "fg", ""),
        ]
        let dump = [
            hostsText(pid: 4170, name: "android.ext.services", uid: "u0a115", source: "585:system/1000"),
            hostsText(pid: 4180, name: "org.lineageos.twelve", uid: "u0a84", types: "0x100", flagged: true, source: nil),
        ].joined(separator: "\n")
        let harness = Harness(processes: processes, states: [4170: "BFGS", 4180: "FGS"], hosts: dump)
        harness.hold([
            GPUWaiter(pid: 4170, command: command(of: "android.ext.services")),
            GPUWaiter(pid: 4180, command: command(of: "org.lineageos.twelve")),
        ])
        await harness.session.tick()
        #expect(harness.freezeCommands.isEmpty)
        #expect(
            harness.logged.contains { $0.contains("2 refused by the policy (1 with a foreground service, 1 foreground through another app)") },
            "\(harness.logged)")
    }

    /// Red: the thaw of an earlier release, started late, ends the watch of a
    /// newer hold or thaws what that hold froze.
    @Test func aThawOfAnEarlierReleaseNeitherEndsNorThawsANewerHold() async {
        let processes = [
            gpuProcess(), (UInt32(4170), "com.example.two", "u0a119", "cch", ""),
            (UInt32(4180), "com.example.three", "u0a120", "cch", ""),
        ]
        let harness = Harness(processes: processes)
        let two = GPUWaiter(pid: 4170, command: "com.example.two")
        let three = GPUWaiter(pid: 4180, command: command(of: "com.example.three"))
        harness.hold([gpuWaiter])
        await harness.session.tick()
        #expect(harness.session.release(), "a release with a process frozen said there was nothing to thaw")
        // The next hold begins before the thaw of that release has started.
        harness.hold([gpuWaiter, two])
        await harness.session.tick()
        #expect(harness.freezeCommands == ["am freeze --sticky 4160", "am freeze --sticky 4170"])
        // The late thaw takes what the first release froze, and nothing else.
        let late = await harness.session.unfreeze()
        #expect(harness.unfreezeCommands == ["am unfreeze 4160"], "\(harness.unfreezeCommands)")
        #expect(late.thawed == 1, "\(late)")
        #expect(await harness.session.frozenPids == [4170] && harness.session.mayHaveFrozen)
        // That hold is still watched, and its release thaws what it froze.
        harness.waiters.reading = GPUWaiterReading(held: true, waiters: [two, three])
        await harness.session.tick()
        #expect(harness.freezeCommands.last == "am freeze --sticky 4180", "the late thaw ended the watch of the newer hold")
        let second = await harness.thaw()
        #expect(second.thawed == 2 && harness.unfreezeCommands == ["am unfreeze 4160", "am unfreeze 4170", "am unfreeze 4180"], "\(harness.unfreezeCommands)")
    }

    /// Red: a release that comes while a thaw runs is left frozen by it, and
    /// the call that joined the thaw is told it is done.
    @Test func aReleaseThatComesWhileAThawRunsIsThawedByIt() async {
        let processes = [gpuProcess(), (UInt32(4170), "com.example.two", "u0a119", "cch", "")]
        let harness = Harness(processes: processes)
        harness.hold([gpuWaiter])
        await harness.session.tick()
        harness.session.release()
        // The next hold froze its process before the first thaw began.
        harness.hold([GPUWaiter(pid: 4170, command: "com.example.two")])
        await harness.session.tick()
        let gate = harness.shell.hold("am unfreeze 4160")
        let thawing = Task { await harness.session.unfreeze() }
        await gate.callerHasCome()
        // Its release comes while the thaw of the first waits on the guest.
        harness.session.release()
        await gate.open()
        let thaw = await thawing.value
        #expect(thaw.thawed == 2 && harness.unfreezeCommands == ["am unfreeze 4160", "am unfreeze 4170"], "\(thaw) \(harness.unfreezeCommands)")
        #expect(await harness.session.frozenPids.isEmpty && !harness.session.mayHaveFrozen)
    }

    /// Red: a thaw asked for while one runs is a second thaw of the same
    /// process, with its own tries.
    @Test func overlappingThawsAreOneThaw() async {
        let harness = Harness()
        let good = Harness.script(processes: [gpuProcess()], playing: [])
        harness.shell.answer { command, nth in
            // Android does not confirm: every try of the pass is made.
            if command == "am unfreeze 4160" { return GuestShellOutput(text: "", exitCode: 0) }
            return try good(command, nth)
        }
        harness.hold([gpuWaiter])
        await harness.session.tick()
        let gate = harness.shell.hold("am unfreeze 4160")
        harness.session.release()
        let first = Task { await harness.session.unfreeze() }
        await gate.callerHasCome()
        let second = Task { await harness.session.unfreeze() }
        #expect(await harness.logLine(containing: "a thaw is already running"), "the second thaw did not join the first")
        await gate.open()
        let one = await first.value
        let other = await second.value
        #expect(harness.shell.count(of: "am unfreeze 4160") == HeldGPUFreezePolicy.unfreezeAttempts, "the second thaw made its own tries")
        #expect(one == other && one.unconfirmed == 1, "\(one) \(other)")
    }

    /// Red: the set kept at the run's end, or a thaw sent to a guest that is
    /// gone.
    @Test func theRunEndForgetsWhatWasFrozen() async {
        let harness = Harness()
        harness.hold([gpuWaiter])
        await harness.session.tick()
        #expect(await harness.session.frozenPids == [4160])
        await harness.session.forget()
        #expect(await harness.session.frozenPids.isEmpty && !harness.session.mayHaveFrozen)
        let before = harness.shell.commands.count
        await harness.thaw()
        #expect(harness.shell.commands.count == before, "a thaw was sent after the run ended")
        #expect(await harness.session.counts == HeldGPUFreezeBook.Counts())
    }

    /// Red: the guest asked while it sleeps.
    @Test func aGuestThatCannotBeAskedIsNotAsked() async {
        let harness = Harness()
        harness.canAsk.value = false
        harness.hold([gpuWaiter])
        await harness.session.tick()
        #expect(harness.shell.commands.isEmpty && harness.waiters.readCount == 0)
        harness.canAsk.value = true
        await harness.session.tick()
        #expect(harness.freezeCommands == ["am freeze --sticky 4160"])
    }

    // MARK: Fail closed

    /// A harness whose guest answers one command with `answer`, and everything
    /// else as a guest does.
    private func harness(answering command: String, with answer: GuestShellOutput) -> Harness {
        let harness = Harness()
        let good = Harness.script(processes: [gpuProcess()], playing: [])
        harness.shell.answer { asked, nth in
            asked == command ? answer : try good(asked, nth)
        }
        return harness
    }

    /// Red: a list with no `act:` field in it (a format that changed) is read
    /// as a guest whose processes host nothing, and a browser is frozen.
    @Test func aListingThatNamesNoActivitiesAnywhereFreezesNothing() async {
        let bare = """
            ACTIVITY MANAGER LRU PROCESSES (dumpsys activity lru)
              Other:
              #12: prcl TRNB -------TI 4160:com.android.chrome:privileged_process0/u0a126
            """
        let harness = harness(answering: AndroidProcessList.command, with: GuestShellOutput(text: bare, exitCode: 0))
        harness.hold([gpuWaiter])
        await harness.session.tick()
        #expect(harness.freezeCommands.isEmpty, "a process was frozen on a list with no activity field")
        #expect(await harness.session.counts.refusals == 1)
        let asked = harness.shell.commands.count
        await harness.session.tick()
        #expect(harness.shell.commands.count == asked, "a list that is not recognized was asked for again")
    }

    /// Red: an audio dump that says nothing recognizable is read as a guest
    /// that plays nothing.
    @Test func anAudioDumpTheParserDoesNotKnowFreezesNothing() async {
        // The filter kept no line at all: an empty dump, or one with no monitor.
        let empty = harness(answering: AudioPlaybackList.command, with: GuestShellOutput(text: "", exitCode: 1))
        empty.hold([gpuWaiter])
        await empty.session.tick()
        #expect(empty.freezeCommands.isEmpty, "an empty audio dump was taken for no player")
        #expect(await empty.session.counts.refusals == 1)
        let asked = empty.shell.commands.count
        await empty.session.tick()
        #expect(empty.shell.commands.count == asked, "an audio dump that is not recognized was asked for again")

        // A player line in a format that changed: its state or owner is gone.
        let changed = [
            "## PlaybackActivityMonitor",
            "  AudioPlaybackConfiguration piid:71 deviceIds:[] type:android.media.AudioTrack u/pid:10129/4160 playerState:active",
        ].joined(separator: "\n")
        let format = harness(answering: AudioPlaybackList.command, with: GuestShellOutput(text: changed, exitCode: 0))
        format.hold([gpuWaiter])
        await format.session.tick()
        #expect(format.freezeCommands.isEmpty, "a player line with no state was taken for no player")
        #expect(await format.session.counts.refusals == 1)

        // A command that failed is read again at the next reading, not decided.
        let failed = harness(answering: AudioPlaybackList.command, with: GuestShellOutput(text: "", exitCode: 2))
        failed.hold([gpuWaiter])
        await failed.session.tick()
        #expect(failed.freezeCommands.isEmpty && failed.shell.count(of: AudioPlaybackList.command) == 1)
        #expect(await failed.session.counts.refusals == 0, "a failed command was taken for a decision")
        await failed.session.tick()
        #expect(failed.shell.count(of: AudioPlaybackList.command) == 2, "a failed command was not asked again")

        // The dump of a guest that plays nothing names its monitor and no player.
        let quiet = harness(
            answering: AudioPlaybackList.command,
            with: GuestShellOutput(text: "## PlaybackActivityMonitor\n  players:\n", exitCode: 0))
        quiet.hold([gpuWaiter])
        await quiet.session.tick()
        #expect(quiet.freezeCommands == ["am freeze --sticky 4160"], "a dump with no player refused a waiter")
    }

    // MARK: Identity at the action

    /// Red: a frozen pid that is gone stays in the book, is tried again at
    /// every release ahead of live ones, and keeps the next return waiting.
    @Test func aFrozenProcessThatIsGoneIsTriedAtOneReleaseOnly() async {
        let harness = Harness()
        let good = Harness.script(processes: [gpuProcess()], playing: [])
        let gone = AskBox()
        gone.value = false
        harness.shell.answer { command, nth in
            if gone.value, command == "am unfreeze 4160" { return GuestShellOutput(text: "", exitCode: 0) }
            if gone.value, command == "cat /proc/4160/comm" {
                return GuestShellOutput(text: "cat: /proc/4160/comm: No such file or directory\n", exitCode: 1)
            }
            return try good(command, nth)
        }
        harness.hold([gpuWaiter])
        await harness.session.tick()
        #expect(await harness.session.frozenPids == [4160])
        gone.value = true
        let thaw = await harness.thaw()
        #expect(harness.shell.count(of: "am unfreeze 4160") == 1, "a process that is gone was tried more than once")
        #expect(thaw == HeldGPUThaw(thawed: 0, unconfirmed: 0, retries: 0, gone: 1), "\(thaw)")
        #expect(await harness.session.frozenPids.isEmpty && !harness.session.mayHaveFrozen)
        let before = harness.shell.commands.count
        await harness.thaw()
        #expect(harness.shell.commands.count == before, "a later release asked about a process that is gone")
    }

    /// Red: a pid that another process holds now is frozen as the process
    /// that was named, or thawed as one.
    @Test func aPidAnotherProcessHoldsIsNeitherFrozenNorThawed() async {
        let good = Harness.script(processes: [gpuProcess()], playing: [])
        let replaced = GuestShellOutput(text: "other.process\n", exitCode: 0)
        // At the freeze: the comm is read after the lists and before the command.
        let atFreeze = Harness()
        atFreeze.shell.answer { command, nth in
            if command == "cat /proc/4160/comm" { return replaced }
            return try good(command, nth)
        }
        atFreeze.hold([gpuWaiter])
        await atFreeze.session.tick()
        #expect(atFreeze.freezeCommands.isEmpty, "a pid that another process holds was frozen")
        #expect(await atFreeze.session.counts.refusals == 1)
        let commands = atFreeze.shell.commands
        #expect(commands == [AndroidProcessList.command, AudioPlaybackList.command, "cat /proc/4160/comm"], "\(commands)")
        // At the thaw: the first try is not confirmed, and the comm says so.
        let atThaw = Harness()
        let changed = AskBox()
        changed.value = false
        atThaw.shell.answer { command, nth in
            if changed.value, command == "am unfreeze 4160" { return GuestShellOutput(text: "", exitCode: 0) }
            if changed.value, command == "cat /proc/4160/comm" { return replaced }
            return try good(command, nth)
        }
        atThaw.hold([gpuWaiter])
        await atThaw.session.tick()
        changed.value = true
        let thaw = await atThaw.thaw()
        #expect(atThaw.shell.count(of: "am unfreeze 4160") == 1, "a process that replaced the frozen one was thawed again")
        #expect(thaw.gone == 1 && thaw.thawed == 0 && thaw.unconfirmed == 0, "\(thaw)")
        #expect(await atThaw.session.frozenPids.isEmpty && !atThaw.session.mayHaveFrozen)
    }

    /// Red: a comm that could not be read is taken for a process that is gone
    /// or replaced: nothing is frozen for good, and nothing frozen is let go.
    @Test func aCommThatCannotBeReadChangesNothing() async {
        let good = Harness.script(processes: [gpuProcess()], playing: [])
        let broken = AskBox()
        broken.value = true
        let atFreeze = Harness()
        atFreeze.shell.answer { command, nth in
            if broken.value, command == "cat /proc/4160/comm" { throw ShellFailure() }
            return try good(command, nth)
        }
        atFreeze.hold([gpuWaiter])
        await atFreeze.session.tick()
        #expect(atFreeze.freezeCommands.isEmpty, "a process whose comm was not read was frozen")
        #expect(await atFreeze.session.counts.refusals == 0, "an unread comm was taken for a decision")
        broken.value = false
        await atFreeze.session.tick()
        #expect(atFreeze.freezeCommands == ["am freeze --sticky 4160"], "the waiter was not read again")
        // At the thaw: the tries go on, and the process stays booked.
        let atThaw = Harness()
        let failing = AskBox()
        failing.value = false
        atThaw.shell.answer { command, nth in
            if failing.value, command == "am unfreeze 4160" { return GuestShellOutput(text: "", exitCode: 255) }
            if failing.value, command == "cat /proc/4160/comm" { throw ShellFailure() }
            return try good(command, nth)
        }
        atThaw.hold([gpuWaiter])
        await atThaw.session.tick()
        failing.value = true
        let thaw = await atThaw.thaw()
        #expect(atThaw.shell.count(of: "am unfreeze 4160") == HeldGPUFreezePolicy.unfreezeAttempts)
        #expect(thaw == HeldGPUThaw(thawed: 0, unconfirmed: 1, retries: 2, gone: 0), "\(thaw)")
        #expect(await atThaw.session.frozenPids == [4160] && atThaw.session.mayHaveFrozen)
    }

    /// Red: one reading in a hold, or a loop that goes on after the hold.
    /// The loop's wait is held until the test lets it through, so the rows
    /// count readings between waits and no clock is read.
    @Test(.timeLimit(.minutes(1))) func theLoopReadsEverySecondUntilTheHoldEnds() async {
        let wait = SteppedWait()
        let box = WaiterBox()
        let shell = ScriptedShell()
        let session = HeldGPUFreezeSession(
            shell: shell, readWaiters: { box.read() }, wait: { await wait.wait($0) })
        session.beginHold()
        for reading in 1...3 {
            await wait.hasWaited(times: reading)
            #expect(box.readCount == reading, "the loop did not read once before each wait: \(box.readCount) after \(reading)")
            await wait.letOneThrough()
        }
        await wait.hasWaited(times: 4)
        #expect(box.readCount == 4)
        #expect(await wait.durations.allSatisfy { $0 == .seconds(1) })
        session.endHold()
        await wait.letOneThrough()
        // The loop ends without another reading or wait. Nothing comes to
        // be seen here, so a short pause is all that can be asked of it.
        try? await Task.sleep(for: .milliseconds(100))
        #expect(box.readCount == 4, "the loop read after the hold ended")
        #expect(await wait.durations.count == 4, "the loop waited again after the hold ended")
        #expect(shell.commands.isEmpty, "a reading of nobody asked the guest")
    }
}

/// The reading loop's wait between two readings: it comes to a stop at each
/// one and goes on when a test lets it through.
private actor SteppedWait {
    private(set) var durations: [Duration] = []
    private var credit = 0
    private var passing: [CheckedContinuation<Void, Never>] = []
    private var watching: [(times: Int, continuation: CheckedContinuation<Void, Never>)] = []

    func wait(_ duration: Duration) async {
        durations.append(duration)
        let count = durations.count
        for watcher in watching where watcher.times <= count { watcher.continuation.resume() }
        watching.removeAll { $0.times <= count }
        if credit > 0 {
            credit -= 1
            return
        }
        await withCheckedContinuation { passing.append($0) }
    }

    /// Returns once the loop has come to its `times`th wait.
    func hasWaited(times: Int) async {
        if durations.count >= times { return }
        await withCheckedContinuation { watching.append((times, $0)) }
    }

    func letOneThrough() {
        if passing.isEmpty {
            credit += 1
        } else {
            passing.removeFirst().resume()
        }
    }
}
