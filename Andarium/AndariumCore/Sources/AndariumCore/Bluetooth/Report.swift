// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a bug report says of Bluetooth: the switch as the screens show it, iOS's authorization, whether the Android
/// release offers it and whether the run asked for it, then what the session, the controller, the bridge, the gate and
/// the radio counted. One small text file inside Android's report, in plain English, made of fixed words and numbers.
/// It holds no address, name, UUID, key, value or advertising byte, and no number that could stand for one (the
/// opcodes of commands the controller does not handle are the only identifiers of any kind: the guest stack's, not a
/// person's).
public enum BluetoothReport {
    /// The entry's name in the report's archive.
    public static let name = "andarium/bluetooth.txt"

    public struct Input: Equatable, Sendable {
        public var switchOn: Bool
        public var authorization: BluetoothAuthorization
        public var releaseOffers: Bool
        /// The run asked the runtime for the host feature.
        public var requested: Bool
        /// The session's latest snapshot, nil when the run made none.
        public var session: BluetoothSessionSnapshot?
        /// Starts of the run that had no Bluetooth because nothing said the start used the installation's identity.
        public var unconfirmedStarts: Int
        /// The launch made Bluetooth LE available (`BluetoothLEAvailability`). Said only when it did not. The caller
        /// states it: no default stands for it.
        public var availability: BluetoothLEAvailability

        public init(
            switchOn: Bool, authorization: BluetoothAuthorization, releaseOffers: Bool, requested: Bool,
            session: BluetoothSessionSnapshot?, unconfirmedStarts: Int = 0,
            availability: BluetoothLEAvailability
        ) {
            self.switchOn = switchOn
            self.authorization = authorization
            self.releaseOffers = releaseOffers
            self.requested = requested
            self.session = session
            self.unconfirmedStarts = unconfirmedStarts
            self.availability = availability
        }
    }

    public static func entry(_ input: Input) -> BugReportArchive.Entry {
        .init(name: name, data: Data(text(input).utf8))
    }

    public static func text(_ input: Input) -> String {
        var lines = Lines()
        lines.add("bluetooth switch: \(yes(input.switchOn, "on", "off"))")
        // Where the launch does not offer Bluetooth LE nothing read iOS's answer, so the line does not give one.
        lines.add(
            "iOS bluetooth access: \(input.availability.isOn ? words(for: input.authorization) : "not read in this launch")")
        lines.add("Android release offers bluetooth: \(yes(input.releaseOffers))")
        lines.add("this run asked for bluetooth: \(yes(input.requested))")
        // Said only when it is off: the report of a launch that offers Bluetooth keeps its text.
        if !input.availability.isOn { lines.add("bluetooth LE in this launch: not available") }
        // Said only when it happened: the report of any other run keeps its text.
        if input.unconfirmedStarts > 0 { lines.count("starts without bluetooth, identity not confirmed", input.unconfirmedStarts) }
        guard let session = input.session else {
            lines.add("bluetooth session in this run: none")
            return lines.text
        }
        describe(session, &lines)
        return lines.text
    }

    // MARK: The session

    private static func describe(_ session: BluetoothSessionSnapshot, _ lines: inout Lines) {
        lines.add("bluetooth session in this run: \(yes(session.active, "running", "ended"))")
        lines.add("boot of the run: \(session.boot)")
        lines.add("stream to the guest: \(yes(session.streamOpen, "open", "closed"))")
        lines.count("streams opened in the run", session.streamsOpened)
        lines.count("attempts to reach the guest", session.connectAttempts)
        lines.count("attempts that found no guest listener", session.connectAttemptsFailed)
        lines.add("attempts ended for this boot: \(yes(session.gaveUp))")
        lines.add("connecting ended for the run: \(yes(session.reconnectsStopped))")
        lines.add("streams the controller closed, by class: \(classes(session.violationCloses.map { ($0.key.rawValue, $0.value) }))")
        lines.count("times the timer found a deadline already past", session.timerSpins)
        lines.add("iOS radio power: \(words(for: session.iosPower))")
        lines.add("radio power told to the bridge: \(words(for: session.gatePower))")
        lines.add("links ended by the away rule and not yet returned: \(yes(session.linksEnded))")
        lines.count("links now", session.linkCount)
        lines.count("peers known now", session.peerCount)
        lines.count("bytes the controller and the bridge hold", session.memoryUse)
        controller(session.controller, &lines)
        bridge(session.bridge, &lines)
        gate(session.gate, &lines)
        radio(session.radio, &lines)
    }

    private static func controller(_ c: BluetoothCounters, _ lines: inout Lines) {
        lines.count("controller: streams opened", c.streamOpens)
        lines.add("controller: streams closed for a violation, by class: \(classes(c.violationCloses.map { ($0.key.rawValue, $0.value) }))")
        lines.count("controller: streams ended otherwise", c.otherCloses)
        lines.count("controller: links opened", c.linksOpened)
        lines.count("controller: links ended by the guest", c.linksEndedByGuest)
        lines.count("controller: links ended by the radio", c.linksEndedByRadio)
        lines.count("controller: links ended by a reset", c.linksEndedByReset)
        lines.count("controller: commands answered", c.commandsAnswered)
        lines.count("controller: commands shorter than their parameters", c.commandsTooShort)
        lines.count("controller: commands it does not handle", c.unknownCommands)
        lines.add("controller: first opcodes it does not handle: \(c.unknownOpcodes.map { String(format: "0x%04x", $0) }.joined(separator: ", ").nonEmpty ?? "none")")
        lines.count("controller: packets for an unknown handle", c.aclUnknownHandle)
        lines.count("controller: packets with bad flags", c.aclBadFlags)
        lines.count("controller: packets over the credit", c.aclOverCredit)
        lines.count("controller: reports dropped by the rate", c.reportsDroppedByRate)
        lines.count("controller: reports dropped for a full output", c.reportsDroppedByOutput)
        lines.count("controller: frames dropped for a full output", c.framesDroppedByOutput)
        lines.count("controller: calls of the layer from inside its own calls", c.layerReentries)
        lines.count("controller: data the layer offered and it refused", c.aclRefused)
    }

    private static func bridge(_ b: BluetoothBridgeCounters, _ lines: inout Lines) {
        lines.count("bridge: advertisements heard", b.advertisementsHeard)
        lines.count("bridge: advertising fields left out", b.advertisingFieldsDropped)
        lines.count("bridge: peer address collisions", b.peerCollisions)
        lines.count("bridge: peers evicted", b.peerEvictions)
        lines.count("bridge: L2CAP packets dropped", b.l2capDrops)
        lines.count("bridge: signaling answered", b.signalingAnswered)
        lines.count("bridge: pairing refused", b.pairingRefused)
        lines.count("bridge: pairing refusals not sent", b.pairingRefusalsSuppressed)
        lines.count("bridge: ATT requests", b.attRequests)
        lines.count("bridge: ATT errors answered", b.attErrors)
        lines.count("bridge: ATT requests dropped", b.attRequestsDropped)
        lines.count("bridge: malformed ATT packets", b.attMalformed)
        lines.count("bridge: links ended for too many answers", b.controlQueueOverflows)
        lines.count("bridge: table entries left out", b.tableEntriesOmitted)
        lines.count("bridge: values cut", b.valuesCut)
        lines.count("bridge: notifications sent", b.notificationsSent)
        lines.count("bridge: notifications dropped", b.notificationsDropped)
        lines.count("bridge: indications sent", b.indicationsSent)
        lines.count("bridge: indications dropped", b.indicationsDropped)
        lines.count("bridge: values for a characteristic not subscribed", b.valuesUnsubscribed)
        lines.count("bridge: writes without response dropped", b.writesWithoutResponseDropped)
        lines.count("bridge: prepared writes refused", b.preparedWritesRefused)
        lines.count("bridge: discoveries that failed", b.discoveryFailures)
        lines.count("bridge: links ended for a violation", b.linksEndedByViolation)
        lines.count("bridge: links ended by the radio", b.linksEndedByRadio)
        lines.count("bridge: radio events about nothing live", b.radioStale)
        lines.count("bridge: radio events not admitted", b.radioEventsDropped)
    }

    private static func gate(_ g: BluetoothGateCounters, _ lines: inout Lines) {
        lines.count("gate: times the application left the front", g.awayEdges)
        lines.count("gate: times it returned", g.returns)
        lines.count("gate: links ended by the away limit", g.linksEndedByAwayRule)
        lines.count("gate: pending connects ended by the away limit", g.connectsEndedByAwayRule)
        lines.count("gate: advertisements dropped while away", g.advertisementsDroppedAway)
        lines.count("gate: other radio events dropped while the links were ended", g.eventsDroppedWhileEnded)
        lines.count("gate: radio events while away", g.eventsWhileAway)
        lines.count("gate: scans started", g.scanStartsMade)
        lines.count("gate: scan starts held", g.scanStartsHeld)
        lines.count("gate: longest time away, in milliseconds", g.longestAwayMilliseconds)
    }

    private static func radio(_ r: RadioStatistics, _ lines: inout Lines) {
        let f = r.facts
        lines.add("radio: central manager created in the run: \(yes(f.managerCreated))")
        lines.add("radio: iOS access when it was created: \(f.authorizationAtCreation.map(words(for:)) ?? "none")")
        lines.add("radio: iOS power: \(words(for: r.power))")
        lines.add("radio: write length limit, smallest seen: \(f.writeLengthSmallest.map(String.init) ?? "none")")
        lines.add("radio: write length limit, largest seen: \(f.writeLengthLargest.map(String.init) ?? "none")")
        lines.count("radio: times the write length limit grew after the first discovery", f.writeLengthGrew)
        lines.count("radio: descriptor values that were text", f.descriptorValuesString)
        lines.count("radio: descriptor values that were numbers", f.descriptorValuesNumber)
        lines.count("radio: descriptor values that were data", f.descriptorValuesData)
        lines.count("radio: descriptor values of another kind", f.descriptorValuesOther)
        lines.count("radio: advertisements mapped", f.advertisementsMapped)
        lines.count("radio: advertisement fields left out", f.advertisementFieldsOmitted)
        lines.count("radio: peripherals evicted from sight", f.peripheralsEvicted)
        lines.count("radio: connects for a peripheral it had not seen", f.connectsWithoutPeripheral)

        let a = r.attribution
        lines.count("attribution: connects issued", a.connectsIssued)
        lines.count("attribution: cancels issued", a.cancelsIssued)
        lines.count("attribution: connects held for spacing", a.connectsHeldBySpacing)
        lines.count("attribution: connects held behind an end", a.connectsHeldBehindEnd)
        lines.count("attribution: holds released by the timer", a.holdsReleasedByTimer)
        lines.count("attribution: connects that adopted a connection", a.adoptedConnected)
        lines.count("attribution: connects that adopted a connect in progress", a.adoptedConnecting)
        lines.count("attribution: connects that adopted an end in progress", a.adoptedBeingEnded)
        lines.count("attribution: connects on a peripheral that held nothing", a.adoptedNew)
        lines.count("attribution: connections nobody asked for, ended", a.ownerlessConnectionsEnded)
        lines.count("attribution: callbacks no operation owned", a.ownerlessCallbacks)
        for state in RadioPeripheralState.allCases {
            lines.count("attribution: disconnections while \(state.rawValue)", a.disconnectsByState[state] ?? 0)
        }
        lines.count("attribution: disconnections ignored as stale", a.disconnectsIgnoredAsStale)
        lines.count("attribution: discovery chains started", a.chainsStarted)
        lines.count("attribution: discovery chains held", a.chainsHeld)
        lines.count("attribution: discovery chains abandoned", a.chainsAbandoned)
        lines.count("attribution: cancels of a connecting peripheral", a.cancelsOfConnecting)
        lines.count("attribution: connected after a cancel", a.afterCancelConnected)
        lines.count("attribution: failed after a cancel", a.afterCancelFailed)
        lines.count("attribution: disconnected after a cancel", a.afterCancelDisconnected)
        lines.count("attribution: nothing after a cancel", a.afterCancelNothing)
        lines.count("attribution: longest time to a callback after a cancel, in milliseconds", a.longestAfterCancelMilliseconds)
        lines.add("attribution: failures after a cancel, by class: \(classes(a.failuresAfterCancel.map { ($0.key.rawValue, $0.value) }))")
        lines.count("attribution: power leaves", a.powerLeaves)
        lines.count("attribution: connections held at a power leave", a.connectionsAtPowerLeave)
        lines.count("attribution: pending connects held at a power leave", a.pendingConnectsAtPowerLeave)
        lines.count("attribution: disconnections while the power was off", a.disconnectsWhileOff)
        lines.count("attribution: failed connects while the power was off", a.failedConnectsWhileOff)

        let i = r.attributes
        lines.count("attributes: ids assigned", i.idsAssigned)
        lines.count("attributes: discoveries refused for ids", i.idsExhausted)
        lines.count("attributes: operations over the limit of a link", i.operationsOverLimit)
        lines.count("attributes: calls under an id not held", i.unknownIds)
        lines.count("attributes: answers with no operation", i.answersUnmatched)
        lines.count("attributes: rediscoveries in the same order", i.rediscoveriesSameOrder)
        lines.count("attributes: rediscoveries in another order", i.rediscoveriesOtherOrder)
        lines.count("attributes: discoveries with the generic access service", i.discoveriesWithGap)
        lines.count("attributes: discoveries with the generic attribute service", i.discoveriesWithGatt)
        lines.count("attributes: discoveries with the human interface service", i.discoveriesWithHid)
        lines.count("attributes: reads refused for authentication", i.readsRefusedAuthentication)
        lines.count("attributes: reads refused for encryption", i.readsRefusedEncryption)
        lines.count("attributes: reads that then succeeded", i.readsSucceededAfterRefusal)

        let c = r.chains
        lines.count("chains: services left out", c.servicesOmitted)
        lines.count("chains: characteristics left out", c.characteristicsOmitted)
        lines.count("chains: descriptors left out", c.descriptorsOmitted)
        lines.count("chains: included services left out", c.includesOmitted)
        lines.count("chains: callbacks nobody waited for", c.unsolicited)
        lines.count("chains: finished", c.chainsFinished)
        lines.count("chains: failed", c.chainsFailed)
    }

    // MARK: Words

    private static func yes(_ value: Bool, _ yes: String = "yes", _ no: String = "no") -> String { value ? yes : no }

    private static func classes(_ pairs: [(String, Int)]) -> String {
        let sorted = pairs.filter { $0.1 > 0 }.sorted { $0.0 < $1.0 }
        return sorted.isEmpty ? "none" : sorted.map { "\($0.0) \($0.1)" }.joined(separator: ", ")
    }

    private static func words(for authorization: BluetoothAuthorization) -> String {
        switch authorization {
        case .notDetermined: "not asked"
        case .restricted: "restricted"
        case .denied: "denied"
        case .allowedAlways: "allowed"
        }
    }

    private static func words(for power: RadioPower) -> String {
        switch power {
        case .unknown: "not known"
        case .on: "on"
        case .off: "off"
        case .unauthorized: "not allowed"
        case .unsupported: "not supported"
        }
    }

    private struct Lines {
        private(set) var text = ""

        mutating func add(_ line: String) { text += line + "\n" }
        mutating func count(_ label: String, _ value: Int) { add("\(label): \(value)") }
    }
}

extension String {
    fileprivate var nonEmpty: String? { isEmpty ? nil : self }
}
