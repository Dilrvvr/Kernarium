// SPDX-License-Identifier: GPL-2.0-or-later

// A test-only tool: the application's side of Android's fingerprint sensor, with a scripted person and a
// scripted device where the application has a screen and iOS. It runs the application's own host code
// (`BiometricLinkRun`, the machine, the stream and the pairing) against the guest's sensor through the macOS
// launcher's `--vsock-forward` to port 706, and prints what happens on the link as JSON lines, in the shapes
// the Android biometric runner's phone stand-in logs (tests/integration/android/biometric). It reads commands
// from standard input, one per line:
//
//   scenario DEFAULT [OUTCOME,OUTCOME,...]  what the person does for each request, one outcome each in order
//                                           and DEFAULT when none is left (match, miss, cancel, unavailable,
//                                           hold, drop)
//   boot PORT                               Android has booted: the link opens at the forward on PORT
//   drop                                    the link is cut
//   guest-stop                              the guest the link belongs to is gone
//   domain-change | domain-restore          the device's faces change, or are the setup's again
//   machine NAME [own]                      the run is that of another virtual machine, over the same store;
//                                           `own` gives it a generation of its own first, as a machine already
//                                           set up on this device has
//   retire                                  the machine's generation is retired, as an erase or a delete does
//   regenerate                              the machine's generation is retired and made again, as an erase
//                                           followed by a new setup does, while the guest keeps its old tag
//   background | foreground                 the application leaves the front, or returns
//   pause | resume                          the guest is suspended, or runs again
//   arm-stale                               the control that shows now is the one the next taps are for
//   stale-tap [COUNT]                       COUNT taps (one by default) for the armed control, whatever shows
//                                           now: each must end as a tap for a request that is gone
//   stale-close                             the person's close of the armed control, whatever shows now: it must
//                                           close nothing of the request that shows now
//   act                                     the person taps the control that shows now, and iOS says yes
//   quit
//
// It is never linked into the application.

import AndariumCore
import Darwin
import Foundation
import Security

// MARK: Output

/// What the tool tells, one JSON object a line. It never prints a nonce, a tag, a secret or a face.
private final class Journal: @unchecked Sendable {
    private let lock = NSLock()
    private let start = DispatchTime.now().uptimeNanoseconds

    func emit(_ event: String, _ fields: [String: Any] = [:]) {
        var entry = fields
        entry["ev"] = event
        entry["t"] = (Double(DispatchTime.now().uptimeNanoseconds - start) / 1e6).rounded() / 1000
        guard let data = try? JSONSerialization.data(withJSONObject: entry, options: [.sortedKeys]) else { return }
        lock.lock()
        defer { lock.unlock() }
        FileHandle.standardOutput.write(data + Data("\n".utf8))
    }
}

private let journal = Journal()

// MARK: The scenario

/// What the person does for each request: the queue's next outcome, else the default.
private final class Scenario: @unchecked Sendable {
    static let outcomes = ["match", "miss", "cancel", "unavailable", "hold", "drop"]
    private let lock = NSLock()
    private var fallback = "match"
    private var queue: [String] = []

    func set(default fallback: String, queue: [String]) {
        lock.withLock {
            self.fallback = fallback
            self.queue = queue
        }
        journal.emit("scenario", ["default": fallback, "queued": queue.count])
    }

    func take() -> (outcome: String, queued: Int) {
        lock.withLock {
            let outcome = queue.isEmpty ? fallback : queue.removeFirst()
            return (outcome, queue.count)
        }
    }
}

private let scenario = Scenario()

// MARK: The device

/// The pairing secret, in a file of the probe's folder: the Keychain's place.
private struct FileSecrets: PairingSecretStore {
    let url: URL

    func read() -> PairingSecretRead {
        guard let data = try? Data(contentsOf: url) else { return .absent }
        return data.count == BiometricProtocol.secretSize ? .present(Array(data)) : .unreadable
    }

    func createIfAbsent() -> PairingSecretRead {
        if case .absent = read() {
            var bytes = [UInt8](repeating: 0, count: BiometricProtocol.secretSize)
            guard SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes) == errSecSuccess else {
                return .unreadable
            }
            guard (try? Data(bytes).write(to: url, options: .withoutOverwriting)) != nil else { return read() }
        }
        return read()
    }
}

/// The device's faces: one state, or another after `domain-change`.
@MainActor
private final class Domain: BiometricDomainReading {
    var changed = false
    func read() -> BiometricDomain { .hash(changed ? [9, 9, 9, 9] : [1, 2, 3, 4]) }
}

/// What iOS answers a check, as the person's scripted action says; it answers at once.
@MainActor
private final class Device: BiometricDeviceAsking {
    var next = BiometricDeviceResult.matched
    /// How often iOS was asked.
    private(set) var asked = 0
    func ask(reason: String) async -> BiometricDeviceResult {
        asked += 1
        return next
    }
    func abandon() { journal.emit("sheet-closed") }
}

/// The control and the application's presence, as far as a request is concerned.
@MainActor
private final class Screen: BiometricScreen {
    var presentationHolds = true
    let presentationCovered = false
    var placeInWords: String { presentationHolds ? "in front" : "not in front" }
    let presentation: BiometricPresentation? = BiometricPresentation()
    private(set) var request: BiometricFrame.Kind?
    /// The showing the control carries: what a person's act names.
    private(set) var shown = 0

    var hasRequest: Bool { request != nil }
    func requestArrived(_ kind: BiometricFrame.Kind, shown: Int) {
        request = kind
        self.shown = shown
        journal.emit("control", ["shown": true, "kind": kind == .enrol ? "enrol" : "auth"])
    }
    func requestContinued(shown: Int) { self.shown = shown }
    func requestEnded() {
        guard request != nil else { return }
        request = nil
        journal.emit("control", ["shown": false])
    }
    func facesChanged() {
        request = nil
        journal.emit("faces-changed")
    }
    func linkLost() {
        request = nil
        journal.emit("link-lost")
    }
}

// MARK: The link

/// A connection to the forward on the port `boot` named. The forward accepts before the guest listens and
/// then closes the connection; a vsock to a guest that does not listen is refused, which the host machine
/// retries. A connection that is closed as soon as it is made is that refusal.
private struct ForwardOpener: GuestStreamOpener {
    final class Port: @unchecked Sendable {
        private let lock = NSLock()
        private var number: UInt16 = 0
        var value: UInt16 {
            get { lock.withLock { number } }
            set { lock.withLock { number = newValue } }
        }
    }

    let port: Port

    func openStream() throws -> Int32 {
        let descriptor = socket(AF_INET, SOCK_STREAM, 0)
        guard descriptor >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
        var address = sockaddr_in()
        address.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        address.sin_family = sa_family_t(AF_INET)
        address.sin_port = port.value.bigEndian
        address.sin_addr.s_addr = inet_addr("127.0.0.1")
        var timeout = timeval(tv_sec: 0, tv_usec: 250_000)
        setsockopt(descriptor, SOL_SOCKET, SO_SNDTIMEO, &timeout, socklen_t(MemoryLayout<timeval>.size))
        let result = withUnsafePointer(to: &address) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                connect(descriptor, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard result == 0 else {
            let code = errno
            close(descriptor)
            throw POSIXError(POSIXErrorCode(rawValue: code) ?? .EIO)
        }
        var poller = pollfd(fd: descriptor, events: Int16(POLLIN), revents: 0)
        if poll(&poller, 1, 300) > 0 {
            var byte: UInt8 = 0
            if recv(descriptor, &byte, 1, MSG_PEEK) <= 0 {
                close(descriptor)
                throw POSIXError(.ECONNREFUSED)
            }
        }
        return descriptor
    }
}

/// Where the stream's events find the link that sees them: the stream is made before the link that wraps it.
private final class LinkBox: @unchecked Sendable {
    private let lock = NSLock()
    private var held: ObservedLink?
    var link: ObservedLink? {
        get { lock.withLock { held } }
        set { lock.withLock { held = newValue } }
    }
}

/// The real stream, seen: every frame that crosses it is told in the runner's shapes, and a request takes the
/// scenario's next outcome as it arrives.
private final class ObservedLink: BiometricSensorLink, @unchecked Sendable {
    private let inner: BiometricSensorLink
    private let lock = NSLock()
    private var requests: [UInt64: (kind: String, arrived: DispatchTime, answered: Bool)] = [:]
    private var links = 0
    private var hello = false

    init(inner: BiometricSensorLink) { self.inner = inner }

    func open() { inner.open() }
    func close() { inner.close() }

    /// The test cuts the connection: it ends, and the log says so, as the sensor's own close does.
    func cut() {
        lock.withLock { hello = false }
        journal.emit("closed", ["reason": "dropped"])
        inner.close()
    }
    func setPaused(_ paused: Bool) { inner.setPaused(paused) }

    func send(_ frame: BiometricFrame) {
        switch frame.kind {
        case .ready:
            journal.emit("ready")
        case .result:
            let milliseconds = lock.withLock { () -> Int in
                var elapsed = 0
                if var request = requests[frame.number] {
                    elapsed = Int(
                        (DispatchTime.now().uptimeNanoseconds - request.arrived.uptimeNanoseconds) / 1_000_000)
                    request.answered = true
                    requests[frame.number] = request
                }
                return elapsed
            }
            let outcome = frame.payload.first.flatMap(BiometricFrame.Outcome.init(rawValue:))
            let name = outcome.map { "\($0)" } ?? "?"
            var fields: [String: Any] = [
                "n": frame.number, "result": name, "with_tag": frame.payload.count > 1, "latency_ms": milliseconds,
            ]
            // The host matches an AUTH only when the tag it carries is the one the host's own derivation gives.
            if outcome == .match, lock.withLock({ requests[frame.number]?.kind }) == "auth" { fields["tag_ok"] = true }
            journal.emit("answer", fields)
        default:
            break
        }
        inner.send(frame)
    }

    /// An event of the stream, seen on its way to the run; a request goes on with the outcome the scenario gave it.
    func observe(_ event: BiometricStream.Event, then forward: (BiometricStream.Event, String?) -> Void) {
        switch event {
        case .opened:
            links += 1
            journal.emit("connect", ["link": links])
            forward(event, nil)
        case .attemptFailed:
            journal.emit("connect-failed")
            forward(event, nil)
        case .lost:
            journal.emit("closed", ["reason": lock.withLock { hello } ? "peer-closed" : "closed-before-hello"])
            lock.withLock { hello = false }
            forward(event, nil)
        case .malformed(let failure):
            journal.emit("protocol-error", ["reason": "\(failure)"])
            journal.emit("closed", ["reason": "protocol-error"])
            forward(event, nil)
        case .frame(let frame):
            switch frame.kind {
            case .hello:
                lock.withLock { hello = true }
                journal.emit("hello")
                forward(event, nil)
            case .enrol, .auth:
                let (outcome, queued) = scenario.take()
                let kind = frame.kind == .enrol ? "enrol" : "auth"
                lock.withLock { requests[frame.number] = (kind, .now(), false) }
                var fields: [String: Any] = ["n": frame.number, "kind": kind, "outcome": outcome, "queued": queued]
                if let subject = frame.subject {
                    fields["user"] = subject.user
                    fields["template"] = subject.template
                }
                journal.emit("request", fields)
                forward(event, outcome)
            case .cancel:
                let (milliseconds, answered) = lock.withLock { () -> (Int?, Bool) in
                    guard let request = requests[frame.number] else { return (nil, false) }
                    return (
                        Int((DispatchTime.now().uptimeNanoseconds - request.arrived.uptimeNanoseconds) / 1_000_000),
                        request.answered
                    )
                }
                var fields: [String: Any] = ["n": frame.number, "after_answer": answered]
                fields["after_ms"] = milliseconds
                journal.emit("cancel", fields)
                forward(event, nil)
            default:
                forward(event, nil)
            }
        }
    }
}

// MARK: The probe

@MainActor
private final class Probe {
    let folder: URL
    var machine: String
    let screen = Screen()
    let domain = Domain()
    let device = Device()
    let port = ForwardOpener.Port()
    let secrets: FileSecrets
    let generations: PairingGenerations
    private(set) var run: BiometricLinkRun!
    private let box = LinkBox()
    private var observed: ObservedLink? { box.link }
    private var inFront = true
    /// The showing of the control that `arm-stale` named.
    private var staleShown: Int?

    init(folder: URL, machine: String) {
        self.folder = folder
        self.machine = machine
        secrets = FileSecrets(url: folder.appendingPathComponent("pairing-secret"))
        generations = PairingGenerations(root: folder.appendingPathComponent("generations"))
        makeRun()
    }

    private func makeRun() {
        let port = port
        let box = box
        let probe = self
        run = BiometricLinkRun(
            machine: machine, screen: screen, generations: generations, secrets: secrets, domain: domain,
            asker: device, trace: { journal.emit("trace", ["line": $0]) },
            makeLink: { handler in
                let stream = BiometricStream(opener: ForwardOpener(port: port)) { event in
                    probe.arrived(event, box: box, deliver: handler)
                }
                let link = ObservedLink(inner: stream)
                box.link = link
                return link
            })
        run.didBecomeActive()
    }

    /// An event of the stream on its queue: seen, then the main thread's.
    nonisolated private func arrived(
        _ event: BiometricStream.Event, box: LinkBox, deliver: @escaping @Sendable (BiometricStream.Event) -> Void
    ) {
        guard let link = box.link else { return deliver(event) }
        link.observe(event) { event, outcome in
            guard let outcome else { return deliver(event) }
            // The person's action comes after the run has the request, and an unavailable request is one the
            // application cannot show: the screen does not hold while the request is taken.
            DispatchQueue.main.async {
                MainActor.assumeIsolated { self.screen.presentationHolds = outcome != "unavailable" && self.inFront }
            }
            deliver(event)
            DispatchQueue.main.async { MainActor.assumeIsolated { self.person(outcome) } }
        }
    }

    /// What the scripted person does about the control that is up.
    private func person(_ outcome: String) {
        screen.presentationHolds = inFront
        switch outcome {
        case "match", "miss":
            device.next = outcome == "match" ? .matched : .notRecognized
            let act = screen.shown
            Task { @MainActor in _ = await run.check(reason: "probe", shown: act) }
        case "cancel":
            run.personCancelled(shown: screen.shown)
        case "drop":
            cut()
        default:
            break
        }
    }

    /// Taps for a control that is no longer the one that shows, a little apart; what each ended as is counted.
    private func staleTaps(_ count: Int, shown: Int) async {
        let asked = device.asked
        var ends: [String: Int] = [:]
        for _ in 0..<count {
            let end = await run.check(reason: "probe", shown: shown)
            ends["\(end)", default: 0] += 1
            try? await Task.sleep(nanoseconds: 2_000_000)
        }
        let withdrawn = ends["withdrawn"] ?? 0
        journal.emit(
            "stale-tap",
            ["count": count, "withdrawn": withdrawn, "other": count - withdrawn, "asked": device.asked - asked])
    }

    private func cut() {
        observed?.cut()
        run.linkEvent(.lost)
    }

    func command(_ line: String) -> Bool {
        let words = line.split(separator: " ").map(String.init)
        guard let name = words.first else { return true }
        switch name {
        case "scenario":
            let queue = words.count > 2 ? words[2].split(separator: ",").map(String.init) : []
            let all = [words.count > 1 ? words[1] : "match"] + queue
            guard all.allSatisfy(Scenario.outcomes.contains) else {
                journal.emit("error", ["command": name, "reason": "an outcome is none of \(Scenario.outcomes)"])
                return true
            }
            scenario.set(default: all[0], queue: queue)
        case "boot":
            guard words.count > 1, let number = UInt16(words[1]) else {
                journal.emit("error", ["command": name, "reason": "boot needs a port"])
                return true
            }
            port.value = number
            run.guestDidStop()
            run.guestWillStart()
            run.guestDidBoot()
            journal.emit("boot", ["port": Int(number)])
        case "drop":
            cut()
        case "guest-stop":
            run.guestDidStop()
            journal.emit("guest-stop")
        case "domain-change", "domain-restore":
            domain.changed = name == "domain-change"
            journal.emit(name)
        case "machine":
            guard words.count > 1 else { return true }
            run.stop()
            machine = words[1]
            if words.count > 2, words[2] == "own" { _ = generations.ensure(machine) }
            makeRun()
            journal.emit("machine")
        case "retire":
            _ = generations.retire(machine)
            journal.emit("retired")
        case "regenerate":
            _ = generations.retire(machine)
            _ = generations.ensure(machine)
            journal.emit("regenerated")
        case "arm-stale":
            staleShown = screen.request == nil ? nil : screen.shown
            journal.emit("armed", ["control": staleShown != nil])
        case "stale-tap":
            guard let shown = staleShown else {
                journal.emit("error", ["command": name, "reason": "no control was armed"])
                return true
            }
            let count = words.count > 1 ? Int(words[1]) ?? 1 : 1
            Task { @MainActor in await self.staleTaps(count, shown: shown) }
        case "stale-close":
            guard let shown = staleShown else {
                journal.emit("error", ["command": name, "reason": "no control was armed"])
                return true
            }
            run.personCancelled(shown: shown)
            journal.emit("stale-close", ["control": screen.request != nil])
        case "act":
            device.next = .matched
            let act = screen.shown
            journal.emit("act", ["control": screen.request != nil])
            Task { @MainActor in _ = await run.check(reason: "probe", shown: act) }
        case "background", "foreground":
            inFront = name == "foreground"
            screen.presentationHolds = inFront
            if inFront { run.didBecomeActive() } else { run.willResignActive() }
            journal.emit(name)
        case "pause", "resume":
            run.setGuestPaused(name == "pause")
            journal.emit(name)
        case "quit":
            run.stop()
            journal.emit("quit")
            return false
        default:
            journal.emit("error", ["command": name, "reason": "unknown"])
        }
        return true
    }
}

// MARK: Main

private func options() -> (folder: URL, machine: String)? {
    var folder: URL?
    var machine = "probe-machine"
    var iterator = CommandLine.arguments.dropFirst().makeIterator()
    while let argument = iterator.next() {
        switch argument {
        case "--folder": folder = iterator.next().map { URL(fileURLWithPath: $0, isDirectory: true) }
        case "--machine": machine = iterator.next() ?? machine
        default: return nil
        }
    }
    return folder.map { ($0, machine) }
}

guard let (folder, machine) = options() else {
    FileHandle.standardError.write(Data("usage: andarium-faceid-probe --folder DIR [--machine NAME]\n".utf8))
    exit(2)
}
try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
private let probe = Probe(folder: folder, machine: machine)
journal.emit("started")

// Commands come from standard input, on a thread of their own, and run on the main thread.
Thread.detachNewThread {
    while let line = readLine() {
        let more = DispatchQueue.main.sync { MainActor.assumeIsolated { probe.command(line) } }
        if !more { break }
    }
    exit(0)
}
dispatchMain()
