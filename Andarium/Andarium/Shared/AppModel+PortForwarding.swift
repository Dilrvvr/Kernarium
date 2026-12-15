// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// Port forwarding in the model: what Settings shows of it and every change to
/// it. The guest's record holds the forwards and the switch for all; the
/// runtime installs them while Android runs. The record is changed only by
/// what the runtime reports applied (`sendPortForward`), so what the screens
/// show is never a value the runtime does not hold.
extension AppModel {
    /// Where the requests go: the runtime, or the source a preview or a test plays.
    var portForwardingSource: (any PortForwardingSource)? {
        #if DEBUG || ANDARIUM_PREVIEW
        if let scriptedPortForwarding { return scriptedPortForwarding }
        #endif
        return driver?.portForwarding
    }

    /// Settings offers the entry: a normal run, whose runtime carries port
    /// forwarding. Recovery has no network for it.
    var offersPortForwarding: Bool {
        guard case .running(.normal) = phase else { return false }
        return portForwardingSource != nil
    }

    var portForwards: [PortForward] { guest?.portForwards ?? [] }

    /// The switch for all.
    var portForwardingAllOn: Bool { guest?.portForwardingOn ?? true }

    func portForward(_ id: UUID) -> PortForward? {
        portForwards.first { $0.id == id }
    }

    /// What the runtime says one forward is doing; a forward that is off, or
    /// that it does not list, is not served.
    func portForwardStatus(_ forward: PortForward) -> PortForwardStatus {
        PortForwardStatus(
            forward: forward, state: session.portForwarding.states[forward.id] ?? .notServed, allOn: portForwardingAllOn)
    }

    /// The Settings entry's value and second line.
    var portForwardingSummary: PortForwardSummary {
        PortForwardSummary(forwards: portForwards, allOn: portForwardingAllOn, states: session.portForwarding.states)
    }

    // MARK: Reading

    /// Reads what each forward is doing and this device's Wi-Fi address. The
    /// runtime is not polled: the Settings row, the list and the page read when
    /// they appear, and the model after every request, at every return to the
    /// front and at each boot.
    func refreshPortForwarding() {
        guard let source = portForwardingSource else { return }
        let state = session.portForwarding
        let states = source.portForwardStates()
        if state.states != states { state.states = states }
        refreshPortForwardingAddress()
    }

    /// The Wi-Fi address, read again: at every path report, appearance and return.
    func refreshPortForwardingAddress() {
        #if DEBUG || ANDARIUM_PREVIEW
        let address = scriptedPortForwarding.map(\.wifiAddress) ?? driver?.localNetworkAddress()
        #else
        let address = driver?.localNetworkAddress()
        #endif
        let state = session.portForwarding
        if state.wifiAddress != address { state.wifiAddress = address }
    }

    /// The system's path changed: the address may have.
    func portForwardingPathReported() {
        guard portForwardingSource != nil else { return }
        refreshPortForwardingAddress()
    }

    /// Hands the runtime the guest's forwards as a run starts, and reads what
    /// they do (nothing yet, with the network not open). A change still out
    /// from before comes first: its answer is saved, and then the list goes in.
    func handPortForwardsToRuntime() {
        guard let source = portForwardingSource, let guest else { return }
        guard !portForwardingRequestOut else {
            portForwardingHandOverWaits = true
            return
        }
        portForwardingHandOverWaits = false
        source.setPortForwards(guest.portForwards, on: guest.portForwardingOn)
        refreshPortForwarding()
    }

    /// Andarium came back to the front: the runtime is asked to check its
    /// listeners and connections, one request at every return whatever the
    /// guest holds, and the states are read after it.
    func portForwardingBecameActive() {
        sendPortForwardingCheck()
    }

    /// The list or a forward's page appeared: the states are shown as they are,
    /// and the runtime is asked to check, which tries a forward that is on and
    /// does not listen again, before they are read once more.
    func portForwardingPageAppeared() {
        refreshPortForwarding()
        // A check that is out will read them: appearances do not stack checks.
        if portForwardingChecksOut == 0 { sendPortForwardingCheck() }
    }

    /// The Settings row appeared: it reads the states again; Settings only reads.
    func portForwardingEntryAppeared() {
        refreshPortForwarding()
    }

    /// Android finished booting, and the forwards were bound with the network: what
    /// each does is read, and the runtime is asked to check, which brings its list
    /// to the saved forwards and tries again a forward that is on and not served
    /// (an in-place reboot keeps the record of one that was turned on and refused).
    func portForwardingBootFinished() {
        refreshPortForwarding()
        sendPortForwardingCheck()
    }

    private func sendPortForwardingCheck() {
        guard let source = portForwardingSource else { return }
        switch phase {
        case .booting, .running: break
        case .home, .failed: return
        }
        let state = session.portForwarding
        portForwardingChecksOut += 1
        portForwardingCheck = Task { [weak self] in
            let done = await source.checkPortForwards()
            guard let self else { return }
            self.portForwardingChecksOut -= 1
            if !done { Self.reportFailedCheck() }
            guard self.session.portForwarding === state else { return }
            self.refreshPortForwarding()
        }
    }

    /// Returns once no request is out and its answer, if it was applied, is
    /// saved. What takes the guest's files or reads its record (an erase, a
    /// snapshot restore) waits for it first: a request out of an earlier run
    /// answers into the guest saved over those files otherwise. The request's
    /// own bounds end the wait (the engine's per-change bound; a stop of the
    /// network answers at once).
    func settlePortForwardingRequest() async {
        while portForwardingRequestOut {
            await withCheckedContinuation { portForwardingSettleWaiters.append($0) }
        }
    }

    /// A check the runtime's worker did not answer in its bound leaves what the
    /// states say as they are: no screen word fits it, so it is in the log.
    private static func reportFailedCheck() {
        print("Andarium: port forwarding check not completed")
    }

    // MARK: Requests

    /// Sends one change to the runtime, and, when it is applied, saves the
    /// record `update` makes. Nil when nothing was sent: a request is out (also
    /// one that a restart or a power off left behind), the run has no source, or
    /// the guest is gone. An applied change is saved whatever became of the
    /// session that sent it: the runtime holds it for the run, across Android's
    /// restart, and the screen shows the record. The states are read afterwards,
    /// whatever the outcome, so the screens show the runtime's own list; a forward
    /// that is on and not yet listening after an applied change (a narrowing waits
    /// for its loopback bind) is checked once, after the record is saved.
    private func sendPortForward(
        _ change: PortForwardRequest.Change, saving update: (inout Guest) -> Void
    ) async -> PortForwardOutcome? {
        guard let source = portForwardingSource, guest != nil else { return nil }
        guard !portForwardingRequestOut else { return nil }
        portForwardingRequestOut = true
        let state = session.portForwarding
        state.busy = true
        defer {
            portForwardingRequestOut = false
            state.busy = false
            session.portForwarding.busy = false
            if portForwardingHandOverWaits { handPortForwardsToRuntime() }
            let waiters = portForwardingSettleWaiters
            portForwardingSettleWaiters = []
            for waiter in waiters { waiter.resume() }
        }
        let outcome = await source.requestPortForward(PortForwardRequest(change: change))
        guard guest != nil else { return nil }
        if outcome == .applied {
            update(&guest!)
            persistNow()
        }
        // The page's state is the session's: a session that was replaced reads at its boot.
        guard session.portForwarding === state else { return outcome }
        refreshPortForwarding()
        if outcome == .applied, case .forward(_, let after?) = change, after.on,
            state.states[after.id] != .listening
        {
            if await source.checkPortForwards() == false { Self.reportFailedCheck() }
            if session.portForwarding === state { refreshPortForwarding() }
        }
        return outcome
    }

    private func store(_ forward: PortForward, in guest: inout Guest) {
        if let index = guest.portForwards.firstIndex(where: { $0.id == forward.id }) {
            guest.portForwards[index] = forward
        } else {
            guest.portForwards.append(forward)
        }
    }

    /// The checkmark and "Apply Changes": the draft's forward, checked, then
    /// applied. A name alone is saved with no request. Nil when nothing was
    /// done (a request is out).
    func applyPortForward(_ draft: PortForwardDraft, to stored: PortForward) async -> PortForwardResult? {
        let others = portForwards.filter { $0.id != stored.id }
        let after: PortForward
        switch draft.resolve(editing: stored, among: others) {
        case .failure(let refusal): return .refused(Self.problem(refusal))
        case .success(let forward): after = forward
        }
        if after == stored { return .applied }
        if draft.isNameOnly(stored) {
            guard !portForwardingRequestOut else { return nil }
            store(after, in: &guest!)
            persistNow()
            return .applied
        }
        let outcome = await sendPortForward(.forward(before: stored, after: after)) { store(after, in: &$0) }
        return outcome.map { Self.result($0, before: stored, after: after) }
    }

    /// Add: the forward comes into being as one request, on, once the checks
    /// pass. A refusal creates nothing.
    func addPortForward(_ draft: PortForwardDraft) async -> PortForwardResult? {
        let after: PortForward
        switch draft.resolve(editing: nil, among: portForwards) {
        case .failure(let refusal): return .refused(Self.problem(refusal))
        case .success(let forward): after = forward
        }
        let outcome = await sendPortForward(.forward(before: nil, after: after)) { store(after, in: &$0) }
        return outcome.map { Self.result($0, before: nil, after: after) }
    }

    /// A forward's own switch, which acts at once.
    func setPortForward(_ id: UUID, on: Bool) async {
        guard let before = portForward(id), before.on != on else { return }
        let after = before.with(on: on)
        let outcome = await sendPortForward(.forward(before: before, after: after)) { store(after, in: &$0) }
        reportUnapplied(outcome, before: before, after: after)
    }

    /// "Other devices can connect" turned off: never waits for the checkmark,
    /// and restarts the forward with its stored ports.
    func narrowPortForward(_ id: UUID) async -> PortForwardResult? {
        guard let before = portForward(id) else { return nil }
        guard before.otherDevices else { return .applied }
        let after = before.with(otherDevices: false)
        let outcome = await sendPortForward(.forward(before: before, after: after)) { store(after, in: &$0) }
        return outcome.map { Self.result($0, before: before, after: after) }
    }

    /// Delete: the listeners close and the connections end, then the record
    /// goes. Whether the forward is gone.
    @discardableResult
    func deletePortForward(_ id: UUID) async -> Bool {
        guard let before = portForward(id) else { return false }
        let outcome = await sendPortForward(.forward(before: before, after: nil)) { $0.portForwards.removeAll { $0.id == id } }
        reportUnapplied(outcome, before: before, after: before)
        return outcome == .applied
    }

    /// The switch for all.
    func setPortForwardingAll(on: Bool) async {
        guard guest?.portForwardingOn != on else { return }
        _ = await sendPortForward(.all(on: on)) { $0.portForwardingOn = on }
    }

    // MARK: Words for a result

    private static func problem(_ refusal: PortForwardRefusal) -> PortForwardProblem {
        PortForwardProblem(
            place: refusal.field == .devicePort ? .devicePort : .androidPort, text: PortForwardWords.refusal(refusal))
    }

    /// The reason a request the runtime did not apply shows: its own, or the
    /// words for a request that expired.
    private static func reason(_ outcome: PortForwardOutcome, for forward: PortForward) -> String? {
        switch outcome {
        case .applied: nil
        case .refused(let failure): PortForwardWords.reason(failure, devicePort: forward.devicePort)
        case .expired: PortForwardWords.reason(.other(forward.transport), devicePort: forward.devicePort)
        }
    }

    private static func result(_ outcome: PortForwardOutcome, before: PortForward?, after: PortForward) -> PortForwardResult {
        guard let text = reason(outcome, for: after) else { return .applied }
        // A turn-on of "Other devices can connect" alone is refused under its own switch.
        let widensAlone = before.map {
            $0.androidPort == after.androidPort && $0.devicePort == after.devicePort && $0.transport == after.transport
                && after.otherDevices && !$0.otherDevices
        } ?? false
        return .refused(PortForwardProblem(place: widensAlone ? .otherDevices : .devicePort, text: text))
    }

    /// A switch or a delete the runtime did not apply changes nothing; the
    /// forward's name and the reason tell the person.
    private func reportUnapplied(_ outcome: PortForwardOutcome?, before: PortForward, after: PortForward) {
        guard let outcome, let text = Self.reason(outcome, for: after) else { return }
        alert = AppAlert(title: before.displayName, message: text)
    }
}
