// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The runtime's four port forwarding calls (runtime API 63) as the loader
/// exports them, in the application's own types. A test supplies its own.
nonisolated struct PortForwardingCalls: Sendable {
    /// One saved record changes on a zero result: a nil `before` adds one and a
    /// nil `after` deletes it. `detail` is what the runtime says of the forward
    /// when it says anything. With a network it waits for the runtime's worker,
    /// up to its own bound, so a request never calls it on the main actor. The
    /// hand-over does: with no network it waits for nothing, and one deferred
    /// behind a request of an earlier run may run with the network up, where a
    /// bind the runtime refuses is kept with its reason for a check to try
    /// again, and a stalled worker holds it up to the runtime's bound. A change
    /// the end of the run or that bound interrupts is not decided: the runtime
    /// may hold the record changed or as it was.
    var change: @Sendable (PortForwardRuntimeRecord?, PortForwardRuntimeRecord?) -> (
        result: Int32, detail: PortForwardRuntimeStatus?
    )
    /// The switch for all. Zero when applied.
    var enable: @Sendable (Bool) -> Int32
    /// The saved forwards and what each does; nil when no runtime is loaded to answer.
    var states: @Sendable () -> [PortForwardRuntimeStatus]?
    /// The check of the runtime's listeners, UDP sockets and accepted connections.
    /// Zero when the worker made its pass; it waits for it, up to the runtime's bound.
    var check: @Sendable () -> Int32
}

nonisolated extension PortForwardingCalls {
    /// The loader's calls: the runtime that is loaded for the process.
    static let loader = PortForwardingCalls(
        change: { before, after in
            var detail = kernarium_runtime_port_forward_state()
            let result = withOptionalPointer(to: before.map(Self.c)) { old in
                withOptionalPointer(to: after.map(Self.c)) { new in
                    kernarium_runtime_loader_set_port_forwards(old, new, &detail)
                }
            }
            return (result, detail.forward.id == 0 ? nil : Self.status(detail))
        },
        enable: { kernarium_runtime_loader_enable_port_forwarding($0 ? 1 : 0) },
        states: {
            var buffer = [kernarium_runtime_port_forward_state](
                repeating: kernarium_runtime_port_forward_state(), count: PortForwardLimits.maximumForwards)
            let count = buffer.withUnsafeMutableBufferPointer {
                kernarium_runtime_loader_port_forward_states($0.baseAddress, $0.count)
            }
            guard count >= 0 else { return nil }
            return buffer.prefix(Int(count)).map(Self.status)
        },
        check: { kernarium_runtime_loader_check_port_forwards() })

    private static func c(_ record: PortForwardRuntimeRecord) -> kernarium_runtime_port_forward {
        kernarium_runtime_port_forward(
            id: record.id, host_port: record.hostPort, guest_port: record.guestPort, protocols: record.protocols,
            enabled: record.enabled ? 1 : 0, external: record.external ? 1 : 0)
    }

    private static func status(_ state: kernarium_runtime_port_forward_state) -> PortForwardRuntimeStatus {
        PortForwardRuntimeStatus(
            record: PortForwardRuntimeRecord(
                id: state.forward.id, hostPort: state.forward.host_port, guestPort: state.forward.guest_port,
                protocols: state.forward.protocols, enabled: state.forward.enabled != 0,
                external: state.forward.external != 0),
            error: state.error, failedProtocol: state.failed_protocol, listening: state.listening != 0,
            waitingForResume: state.waiting_for_resume != 0)
    }
}

nonisolated private func withOptionalPointer<Value, Result>(
    to value: Value?, _ body: (UnsafePointer<Value>?) -> Result
) -> Result {
    guard var value else { return body(nil) }
    return withUnsafePointer(to: &value) { body($0) }
}

/// Port forwarding's runtime half on the real runtime: the runtime's calls and
/// state reads, behind the seam the model uses. The runtime holds the forwards
/// for the run, installs them while Android runs and settles every change
/// within its own bound; this hands it the stored forwards and the switch for
/// all when a run starts, asks for every change, reads what each forward does
/// and sends the return check. The runtime's forwards are numbered; the
/// application's are found by their `UUID`, and the two are kept together here.
///
/// The runtime's list is meant to be the forwards the application has saved
/// (`desired`): the hand-over and every change the runtime applied make it so,
/// and each check brings the list back to it by what the runtime holds, whatever
/// ordering of interrupted calls left it otherwise (`reconcile`).
///
/// One discipline orders every path that reads or changes the runtime's list or
/// `desired`: a hand-over, a request and a check's pass each hold the one turn,
/// from the start to the update of `desired` and the book, and the turns come
/// in the order asked. `portForwardStates()` only reads, and the check's
/// worker pass (`checkPortForwards`) changes no record.
@MainActor
final class LivePortForwarding: PortForwardingSource {
    private let calls: PortForwardingCalls
    /// Where the requests wait for the runtime, in the order asked, apart from
    /// the pause's own calls: a request may wait for its bound.
    private let requests: DispatchQueue
    /// The queue of the runtime's other waiting calls: the return check comes
    /// after a resume that is still in flight.
    private let effects: DispatchQueue
    private var book = PortForwardRuntimeBook()
    /// The forwards and the switch the model handed over, until the runtime is
    /// loaded and holds them: a hand-over that found no runtime to answer.
    private var handed: (forwards: [PortForward], on: Bool)?
    /// The forwards the runtime is to hold, as saved: what the hand-over
    /// accepted into the list and every change the runtime applied since. A
    /// forward of it the runtime does not hold, or holds otherwise, is made so
    /// by the next check; a forward of the runtime that is not in it is removed.
    private var desired: [PortForward] = []
    /// A hand-over, a request or a check's pass is under way, from its start to
    /// its update of `desired` and the book: one at a time, in the order asked,
    /// so that none acts on what another has read, and one asked after a
    /// hand-over acts on the list it installed.
    private var turnTaken = false
    private var turnsWaiting: [Turn] = []

    private enum Turn {
        /// A request or a check, waiting to go on.
        case task(CheckedContinuation<Void, Never>)
        /// A hand-over, which runs when its turn comes: it waits for no answer.
        case handOver((forwards: [PortForward], on: Bool))
    }

    init(
        calls: PortForwardingCalls = .loader, effects: DispatchQueue,
        requests: DispatchQueue = DispatchQueue(label: "com.imxieyi.andarium.port-forwards", qos: .userInitiated)
    ) {
        self.calls = calls
        self.effects = effects
        self.requests = requests
    }

    private func takeTurn() async {
        if turnTaken {
            await withCheckedContinuation { turnsWaiting.append(.task($0)) }
        } else {
            turnTaken = true
        }
    }

    /// Passes the turn on: a hand-over that is next runs here, and a request or
    /// a check that is next goes on holding it.
    private func endTurn() {
        while !turnsWaiting.isEmpty {
            switch turnsWaiting.removeFirst() {
            case .task(let waiting):
                waiting.resume()
                return
            case .handOver(let list):
                install(list)
            }
        }
        turnTaken = false
    }

    // MARK: A run starts

    /// The model's hand-over as a run starts. The runtime may not be loaded yet;
    /// it is then handed over when it is (`runtimeLoaded`). It takes its place
    /// among the requests and checks that are out, and goes in when its turn
    /// comes.
    func setPortForwards(_ forwards: [PortForward], on: Bool) {
        handOver((forwards, on))
    }

    /// The runtime is loaded and no run has started: what was handed over goes in.
    func runtimeLoaded() {
        guard let handed else { return }
        handOver(handed)
    }

    private func handOver(_ list: (forwards: [PortForward], on: Bool)) {
        guard turnTaken else {
            turnTaken = true
            install(list)
            endTurn()
            return
        }
        turnsWaiting.append(.handOver(list))
    }

    /// Makes the runtime's list the forwards that were handed over, whatever
    /// an earlier run of the process left in it, then the switch for all. The
    /// runtime has no network yet, so this binds nothing: the list is installed
    /// with the network. A hand-over that waited for a request or a check may
    /// find the network up (`Held.add`); what the runtime did not accept or
    /// decide is made so by the next check (`reconcile`). With the turn taken.
    private func install(_ handed: (forwards: [PortForward], on: Bool)) {
        guard let held = calls.states() else {
            self.handed = handed
            return
        }
        var notRemoved = 0
        for status in held where calls.change(status.record, nil).result != 0 { notRemoved += 1 }
        book.releaseAll()
        desired = []
        var refused = 0
        var undecided = 0
        for forward in handed.forwards.prefix(PortForwardLimits.maximumForwards) {
            // A forward is its identity: a second entry that carries one is not installed.
            guard !desired.contains(where: { $0.id == forward.id }) else {
                refused += 1
                continue
            }
            desired.append(forward)
            let id = book.allocate()
            guard let record = PortForwardRuntimeRecord(forward, id: id) else {
                refused += 1
                continue
            }
            switch Held.add(record, calls) {
            case .held:
                book.bind(forward.id, to: id)
            case .undecided:
                book.bind(forward.id, to: id)
                undecided += 1
            case .refused:
                refused += 1
            }
        }
        _ = calls.enable(handed.on)
        self.handed = nil
        print(
            "Andarium: port forwarding handed over (\(handed.forwards.count) forwards, \(refused) not accepted, "
                + "\(undecided) to settle, \(notRemoved) of the runtime's not removed)")
    }

    // MARK: The list against what is saved

    /// One pass over what the runtime holds, read first, against `desired`: a
    /// forward of the runtime that no saved forward owns is removed, a saved
    /// forward the runtime does not hold is added, and one it holds otherwise
    /// (an add that was not decided, a turn-on that did not commit) is made as
    /// saved. A forward the runtime still refuses is tried again by the next
    /// pass. It runs with the turn taken, and not while a hand-over waits for the
    /// runtime to be loaded: that one makes the list anew.
    private func reconcile() async {
        guard handed == nil else { return }
        let wants = desired.compactMap { forward -> (forward: UUID, record: PortForwardRuntimeRecord)? in
            let id = book.id(of: forward.id) ?? book.allocate()
            return PortForwardRuntimeRecord(forward, id: id).map { (forward.id, $0) }
        }
        let calls = calls
        guard let decided = await waiting({ Held.reconcile(wants, calls) }) else { return }
        for (forward, record) in wants {
            switch decided[forward] {
            case .refused?: book.release(forward)
            case .some: book.bind(forward, to: record.id)
            case nil: break
            }
        }
    }

    private func remember(_ forward: PortForward) {
        if let index = desired.firstIndex(where: { $0.id == forward.id }) {
            desired[index] = forward
        } else {
            desired.append(forward)
        }
    }

    // MARK: Reading

    func portForwardStates() -> [UUID: PortForwardState] {
        var states: [UUID: PortForwardState] = [:]
        for status in calls.states() ?? [] {
            if let forward = book.forward(withID: status.record.id) { states[forward] = status.state }
        }
        return states
    }

    // MARK: Requests

    func requestPortForward(_ request: PortForwardRequest) async -> PortForwardOutcome {
        await takeTurn()
        defer { endTurn() }
        switch request.change {
        case .all(let on):
            let calls = calls
            let result = await waiting { calls.enable(on) }
            return PortForwardRuntimeAnswer.outcome(result: result, detail: nil, transport: .tcp)
        case .forward(let before, let after):
            return await change(before: before, after: after)
        }
    }

    private func change(before: PortForward?, after: PortForward?) async -> PortForwardOutcome {
        guard let target = after ?? before else { return .refused(.other(.tcp)) }
        // The change is made on the record the runtime holds for the forward:
        // that is what it compares with, and after an interrupted call it may
        // not be the saved one.
        var old = heldRecord(of: before)
        // A forward the book does not name (the hand-over did not accept it, or
        // a record of an earlier run that would not go is in its way): the list
        // is first brought to the saved forwards, so that the change acts on the
        // record the runtime then holds for it and none that nobody owns is left.
        // Deleting it has nothing to close: it only leaves the saved forwards,
        // and the pass takes out what was in its way.
        if let before, old == nil {
            if after == nil {
                book.release(before.id)
                desired.removeAll { $0.id == before.id }
                await reconcile()
                return .applied
            }
            await reconcile()
            old = heldRecord(of: before)
        }
        let id = old?.id ?? book.allocate()
        let new = after.flatMap { PortForwardRuntimeRecord($0, id: id) }
        // A port the runtime cannot hold is refused as the runtime would.
        if after != nil && new == nil { return .refused(.other(target.transport)) }
        let calls = calls
        let current = old
        let answer = await waiting { calls.change(current, new) }
        let outcome = PortForwardRuntimeAnswer.outcome(
            result: answer.result, detail: answer.detail, transport: target.transport)
        guard outcome == .applied else { return outcome }
        if let after {
            book.bind(after.id, to: id)
            remember(after)
        } else if let before {
            book.release(before.id)
            desired.removeAll { $0.id == before.id }
        }
        // A committed change is applied whatever follows it: a narrowing waits for
        // its loopback bind, which the model asks for after it has saved the record.
        return .applied
    }

    /// The record the runtime holds for a forward the book names, as it holds it.
    private func heldRecord(of forward: PortForward?) -> PortForwardRuntimeRecord? {
        guard let forward, let number = book.id(of: forward.id) else { return nil }
        guard let held = calls.states() else { return PortForwardRuntimeRecord(forward, id: number) }
        return held.first { $0.record.id == number }?.record
    }

    // MARK: The return check

    /// The list is brought to the saved forwards, then the runtime checks its
    /// listeners. The model asks when a boot finishes, at each return to the
    /// front, whenever the list or a forward's page appears, and after a change
    /// that leaves a forward that is on not listening.
    func checkPortForwards() async -> Bool {
        await takeTurn()
        await reconcile()
        endTurn()
        let calls = calls
        let requests = requests
        return await withCheckedContinuation { continuation in
            // The pause's queue only orders the check after a resume that is still
            // in flight; the check waits on the requests' queue, so a quiesce or a
            // settle behind it never waits for the runtime's worker.
            effects.async {
                requests.async { continuation.resume(returning: calls.check() == 0) }
            }
        }
    }

    private func waiting<Answer: Sendable>(_ work: @escaping @Sendable () -> Answer) async -> Answer {
        await withCheckedContinuation { continuation in
            requests.async { continuation.resume(returning: work()) }
        }
    }
}

/// What one try to hold a forward in the runtime's list came to.
nonisolated private enum Held: Sendable {
    /// The runtime holds the forward as asked.
    case held
    /// The runtime refused to hold it at all.
    case refused
    /// The runtime may hold it off, on or not at all: the end of the run or its
    /// bound came before it decided, or a turn-on did not commit (also with a
    /// bind's error, when the gate closed between the bind and the commit). The
    /// record that is held stays, for the next pass to finish. Never a refusal.
    case undecided

    /// Adds one forward to the runtime's list. With the network up (a hand-over
    /// that waited for a request of an earlier run) a forward that is on is
    /// refused when its port is held by another holder, and would be lost to
    /// the list: it is added off and then turned on, which the runtime commits
    /// with the bind's reason, for a check to try again. A forward the list
    /// itself refuses (a duplicate, no room, a port it cannot hold) is refused
    /// the same way.
    static func add(_ record: PortForwardRuntimeRecord, _ calls: PortForwardingCalls) -> Held {
        let first = calls.change(nil, record).result
        if first == 0 { return .held }
        if interrupted(first) { return .undecided }
        guard record.enabled else { return .refused }
        var off = record
        off.enabled = false
        let added = calls.change(nil, off).result
        if interrupted(added) { return .undecided }
        guard added == 0 else { return .refused }
        return change(off, to: record, calls)
    }

    /// The record the runtime holds, made as saved.
    private static func change(
        _ current: PortForwardRuntimeRecord, to record: PortForwardRuntimeRecord, _ calls: PortForwardingCalls
    ) -> Held {
        calls.change(current, record).result == 0 ? .held : .undecided
    }

    /// What the runtime holds, read first, against the saved forwards: a record
    /// no saved forward owns is removed (a removal that fails is found again by
    /// the next pass), and each saved forward is added, made as saved or found
    /// held. Nil when no runtime is loaded to say.
    static func reconcile(
        _ wants: [(forward: UUID, record: PortForwardRuntimeRecord)], _ calls: PortForwardingCalls
    ) -> [UUID: Held]? {
        guard let states = calls.states() else { return nil }
        let wanted = Set(wants.map(\.record.id))
        var records: [UInt64: PortForwardRuntimeRecord] = [:]
        for status in states {
            if wanted.contains(status.record.id) {
                records[status.record.id] = status.record
            } else {
                _ = calls.change(status.record, nil)
            }
        }
        var decided: [UUID: Held] = [:]
        for (forward, record) in wants {
            if let current = records[record.id] {
                decided[forward] = current == record ? .held : change(current, to: record, calls)
            } else {
                decided[forward] = add(record, calls)
            }
        }
        return decided
    }

    /// The runtime's answer is "not decided": the same as an expired request.
    private static func interrupted(_ result: Int32) -> Bool {
        PortForwardRuntimeAnswer.outcome(result: result, detail: nil, transport: .tcp) == .expired
    }
}
