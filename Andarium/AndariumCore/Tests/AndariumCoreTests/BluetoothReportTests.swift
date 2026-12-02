// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// What the bug report says of Bluetooth: fixed words and numbers, never an identifier.
struct BluetoothReportTests {
    /// A session whose every number is its own, counted up in the order the report lists them.
    static func populated() -> BluetoothSessionSnapshot {
        var n = 0
        func next() -> Int {
            n += 1
            return n
        }
        var s = BluetoothSessionSnapshot()
        s.active = true
        s.boot = next()
        s.streamOpen = true
        s.streamsOpened = next()
        s.connectAttempts = next()
        s.connectAttemptsFailed = next()
        s.gaveUp = true
        s.reconnectsStopped = true
        s.violationCloses = [.badHello: next(), .unknownFrameType: next()]
        s.timerSpins = next()
        s.iosPower = .on
        s.gatePower = .off
        s.linksEnded = true
        s.linkCount = next()
        s.peerCount = next()
        s.memoryUse = next()
        s.controller.streamOpens = next()
        s.controller.violationCloses = [.packetFlood: next()]
        s.controller.otherCloses = next()
        s.controller.linksOpened = next()
        s.controller.linksEndedByGuest = next()
        s.controller.linksEndedByRadio = next()
        s.controller.linksEndedByReset = next()
        s.controller.commandsAnswered = next()
        s.controller.commandsTooShort = next()
        s.controller.unknownCommands = next()
        s.controller.unknownOpcodes = [0x2005, 0x0c63]
        s.controller.aclUnknownHandle = next()
        s.controller.aclBadFlags = next()
        s.controller.aclOverCredit = next()
        s.controller.reportsDroppedByRate = next()
        s.controller.reportsDroppedByOutput = next()
        s.controller.framesDroppedByOutput = next()
        s.controller.layerReentries = next()
        s.controller.aclRefused = next()
        s.bridge.advertisementsHeard = next()
        s.bridge.advertisingFieldsDropped = next()
        s.bridge.peerCollisions = next()
        s.bridge.peerEvictions = next()
        s.bridge.l2capDrops = next()
        s.bridge.signalingAnswered = next()
        s.bridge.pairingRefused = next()
        s.bridge.pairingRefusalsSuppressed = next()
        s.bridge.attRequests = next()
        s.bridge.attErrors = next()
        s.bridge.attRequestsDropped = next()
        s.bridge.attMalformed = next()
        s.bridge.controlQueueOverflows = next()
        s.bridge.tableEntriesOmitted = next()
        s.bridge.valuesCut = next()
        s.bridge.notificationsSent = next()
        s.bridge.notificationsDropped = next()
        s.bridge.indicationsSent = next()
        s.bridge.indicationsDropped = next()
        s.bridge.valuesUnsubscribed = next()
        s.bridge.writesWithoutResponseDropped = next()
        s.bridge.preparedWritesRefused = next()
        s.bridge.discoveryFailures = next()
        s.bridge.linksEndedByViolation = next()
        s.bridge.linksEndedByRadio = next()
        s.bridge.radioStale = next()
        s.bridge.radioEventsDropped = next()
        s.gate.awayEdges = next()
        s.gate.returns = next()
        s.gate.linksEndedByAwayRule = next()
        s.gate.connectsEndedByAwayRule = next()
        s.gate.advertisementsDroppedAway = next()
        s.gate.eventsDroppedWhileEnded = next()
        s.gate.eventsWhileAway = next()
        s.gate.scanStartsMade = next()
        s.gate.scanStartsHeld = next()
        s.gate.longestAwayMilliseconds = next()
        s.radio.power = .unauthorized
        s.radio.facts.managerCreated = true
        s.radio.facts.authorizationAtCreation = .allowedAlways
        s.radio.facts.writeLengthSmallest = next()
        s.radio.facts.writeLengthLargest = next()
        s.radio.facts.writeLengthGrew = next()
        s.radio.facts.descriptorValuesString = next()
        s.radio.facts.descriptorValuesNumber = next()
        s.radio.facts.descriptorValuesData = next()
        s.radio.facts.descriptorValuesOther = next()
        s.radio.facts.advertisementsMapped = next()
        s.radio.facts.advertisementFieldsOmitted = next()
        s.radio.facts.peripheralsEvicted = next()
        s.radio.facts.connectsWithoutPeripheral = next()
        let a = RadioAttributionCounters()
        var attribution = a
        attribution.connectsIssued = next()
        attribution.cancelsIssued = next()
        attribution.connectsHeldBySpacing = next()
        attribution.connectsHeldBehindEnd = next()
        attribution.holdsReleasedByTimer = next()
        attribution.adoptedConnected = next()
        attribution.adoptedConnecting = next()
        attribution.adoptedBeingEnded = next()
        attribution.adoptedNew = next()
        attribution.ownerlessConnectionsEnded = next()
        attribution.ownerlessCallbacks = next()
        attribution.disconnectsByState = [.disconnected: next(), .connecting: next(), .connected: next(), .disconnecting: next()]
        attribution.disconnectsIgnoredAsStale = next()
        attribution.chainsStarted = next()
        attribution.chainsHeld = next()
        attribution.chainsAbandoned = next()
        attribution.cancelsOfConnecting = next()
        attribution.afterCancelConnected = next()
        attribution.afterCancelFailed = next()
        attribution.afterCancelDisconnected = next()
        attribution.afterCancelNothing = next()
        attribution.longestAfterCancelMilliseconds = next()
        attribution.failuresAfterCancel = [.connectionFailed: next(), .att: next()]
        attribution.powerLeaves = next()
        attribution.connectionsAtPowerLeave = next()
        attribution.pendingConnectsAtPowerLeave = next()
        attribution.disconnectsWhileOff = next()
        attribution.failedConnectsWhileOff = next()
        s.radio.attribution = attribution
        s.radio.attributes.idsAssigned = next()
        s.radio.attributes.idsExhausted = next()
        s.radio.attributes.operationsOverLimit = next()
        s.radio.attributes.unknownIds = next()
        s.radio.attributes.answersUnmatched = next()
        s.radio.attributes.rediscoveriesSameOrder = next()
        s.radio.attributes.rediscoveriesOtherOrder = next()
        s.radio.attributes.discoveriesWithGap = next()
        s.radio.attributes.discoveriesWithGatt = next()
        s.radio.attributes.discoveriesWithHid = next()
        s.radio.attributes.readsRefusedAuthentication = next()
        s.radio.attributes.readsRefusedEncryption = next()
        s.radio.attributes.readsSucceededAfterRefusal = next()
        s.radio.chains.servicesOmitted = next()
        s.radio.chains.characteristicsOmitted = next()
        s.radio.chains.descriptorsOmitted = next()
        s.radio.chains.includesOmitted = next()
        s.radio.chains.unsolicited = next()
        s.radio.chains.chainsFinished = next()
        s.radio.chains.chainsFailed = next()
        return s
    }

    private func input(session: BluetoothSessionSnapshot? = nil) -> BluetoothReport.Input {
        .init(
            switchOn: true, authorization: .allowedAlways, releaseOffers: true, requested: true, session: session,
            availability: .on)
    }

    @Test func aRunWithoutASessionSaysTheFourFactsAndNothingMore() {
        let text = BluetoothReport.text(
            .init(
                switchOn: false, authorization: .notDetermined, releaseOffers: true, requested: false, session: nil,
                availability: .on))
        #expect(text == """
            bluetooth switch: off
            iOS bluetooth access: not asked
            Android release offers bluetooth: yes
            this run asked for bluetooth: no
            bluetooth session in this run: none

            """)
    }

    @Test func aSessionWithNothingCountedSaysZeros() {
        let text = BluetoothReport.text(input(session: BluetoothSessionSnapshot()))
        #expect(text.hasPrefix("""
            bluetooth switch: on
            iOS bluetooth access: allowed
            Android release offers bluetooth: yes
            this run asked for bluetooth: yes
            bluetooth session in this run: ended
            boot of the run: 0
            stream to the guest: closed
            streams opened in the run: 0
            """))
        #expect(text.contains("streams the controller closed, by class: none\n"))
        #expect(text.contains("controller: first opcodes it does not handle: none\n"))
        #expect(text.contains("radio: central manager created in the run: no\n"))
        #expect(text.contains("radio: iOS access when it was created: none\n"))
    }

    @Test func aRunWithAStartThatHadNoControllerSaysSoAndOtherRunsKeepTheirText() {
        let text = BluetoothReport.text(
            .init(
                switchOn: true, authorization: .allowedAlways, releaseOffers: true, requested: true, session: nil,
                unconfirmedStarts: 1, availability: .on))
        #expect(text == """
            bluetooth switch: on
            iOS bluetooth access: allowed
            Android release offers bluetooth: yes
            this run asked for bluetooth: yes
            starts without bluetooth, identity not confirmed: 1
            bluetooth session in this run: none

            """)
        #expect(!BluetoothReport.text(input()).contains("identity not confirmed"))
    }

    /// A launch that does not offer Bluetooth LE says so, once, and no other launch's report gains a line. The switch
    /// is as the run read it (off, whatever the guest stored), the run asked for nothing, and the line about iOS's
    /// access does not give an answer that nothing read.
    @Test func aLaunchWithoutBluetoothLESaysSoAndOtherReportsKeepTheirText() {
        // Whatever authorization the caller holds, an answer nothing read is not printed.
        for authorization in [BluetoothAuthorization.notDetermined, .restricted, .denied, .allowedAlways] {
            let text = BluetoothReport.text(
                .init(
                    switchOn: false, authorization: authorization, releaseOffers: true, requested: false, session: nil,
                    availability: .off))
            #expect(text.contains("iOS bluetooth access: not read in this launch\n"), "\(authorization)")
            #expect(!text.contains("not asked") && !text.contains("allowed") && !text.contains("not allowed"))
        }
        let text = BluetoothReport.text(
            .init(
                switchOn: false, authorization: .notDetermined, releaseOffers: true, requested: false, session: nil,
                availability: .off))
        #expect(text == """
            bluetooth switch: off
            iOS bluetooth access: not read in this launch
            Android release offers bluetooth: yes
            this run asked for bluetooth: no
            bluetooth LE in this launch: not available
            bluetooth session in this run: none

            """)
        #expect(!BluetoothReport.text(input()).contains("in this launch"))
        #expect(!BluetoothReport.text(input(session: BluetoothSessionSnapshot())).contains("in this launch"))
    }

    @Test func everyAccessAndPowerHasItsOwnWords() {
        let accesses: [BluetoothAuthorization] = [.notDetermined, .restricted, .denied, .allowedAlways]
        let access = accesses.map {
            BluetoothReport.text(
                .init(
                    switchOn: true, authorization: $0, releaseOffers: true, requested: true, session: nil,
                    availability: .on)
            ).split(separator: "\n")[1]
        }
        #expect(Set(access).count == accesses.count)
        let powers: [RadioPower] = [.unknown, .on, .off, .unauthorized, .unsupported]
        let words = powers.map { power -> String in
            var s = BluetoothSessionSnapshot()
            s.iosPower = power
            return BluetoothReport.text(input(session: s)).split(separator: "\n").first { $0.hasPrefix("iOS radio power") }.map(String.init) ?? ""
        }
        #expect(Set(words).count == powers.count)
    }

    @Test func theEntryHasTheNameTheArchiveCarries() {
        let entry = BluetoothReport.entry(input())
        #expect(entry.name == "andarium/bluetooth.txt")
        #expect(String(decoding: entry.data, as: UTF8.self) == BluetoothReport.text(input()))
    }

    @Test func theReportHoldsOnlyFixedLabelsWithNumbersClassesAndWords() {
        let text = BluetoothReport.text(input(session: Self.populated()))
        let value = "(\\d+|yes|no|none|on|off|not known|not allowed|not supported|running|ended|open|closed|allowed|"
            + "(0x[0-9a-f]{4}(, 0x[0-9a-f]{4})*)|([A-Za-z]+ \\d+(, [A-Za-z]+ \\d+)*))"
        for line in text.split(separator: "\n") {
            guard let colon = line.range(of: ": ", options: .backwards) else {
                Issue.record("\(line)")
                continue
            }
            let label = line[..<colon.lowerBound]
            let rest = String(line[colon.upperBound...])
            #expect(label.allSatisfy { $0.isASCII && ($0.isLetter || $0.isNumber || " ,:".contains($0)) }, "\(line)")
            #expect(rest.range(of: "^\(value)$", options: .regularExpression) != nil, "\(line)")
        }
        #expect(text.range(of: "[0-9a-fA-F]{2}[:-][0-9a-fA-F]{2}[:-][0-9a-fA-F]{2}", options: .regularExpression) == nil)
    }

    @Test func aPopulatedSessionIsReportedAsTheGoldenText() {
        let text = BluetoothReport.text(input(session: Self.populated()))
        #expect(text == """
            bluetooth switch: on
            iOS bluetooth access: allowed
            Android release offers bluetooth: yes
            this run asked for bluetooth: yes
            bluetooth session in this run: running
            boot of the run: 1
            stream to the guest: open
            streams opened in the run: 2
            attempts to reach the guest: 3
            attempts that found no guest listener: 4
            attempts ended for this boot: yes
            connecting ended for the run: yes
            streams the controller closed, by class: badHello 5, unknownFrameType 6
            times the timer found a deadline already past: 7
            iOS radio power: on
            radio power told to the bridge: off
            links ended by the away rule and not yet returned: yes
            links now: 8
            peers known now: 9
            bytes the controller and the bridge hold: 10
            controller: streams opened: 11
            controller: streams closed for a violation, by class: packetFlood 12
            controller: streams ended otherwise: 13
            controller: links opened: 14
            controller: links ended by the guest: 15
            controller: links ended by the radio: 16
            controller: links ended by a reset: 17
            controller: commands answered: 18
            controller: commands shorter than their parameters: 19
            controller: commands it does not handle: 20
            controller: first opcodes it does not handle: 0x2005, 0x0c63
            controller: packets for an unknown handle: 21
            controller: packets with bad flags: 22
            controller: packets over the credit: 23
            controller: reports dropped by the rate: 24
            controller: reports dropped for a full output: 25
            controller: frames dropped for a full output: 26
            controller: calls of the layer from inside its own calls: 27
            controller: data the layer offered and it refused: 28
            bridge: advertisements heard: 29
            bridge: advertising fields left out: 30
            bridge: peer address collisions: 31
            bridge: peers evicted: 32
            bridge: L2CAP packets dropped: 33
            bridge: signaling answered: 34
            bridge: pairing refused: 35
            bridge: pairing refusals not sent: 36
            bridge: ATT requests: 37
            bridge: ATT errors answered: 38
            bridge: ATT requests dropped: 39
            bridge: malformed ATT packets: 40
            bridge: links ended for too many answers: 41
            bridge: table entries left out: 42
            bridge: values cut: 43
            bridge: notifications sent: 44
            bridge: notifications dropped: 45
            bridge: indications sent: 46
            bridge: indications dropped: 47
            bridge: values for a characteristic not subscribed: 48
            bridge: writes without response dropped: 49
            bridge: prepared writes refused: 50
            bridge: discoveries that failed: 51
            bridge: links ended for a violation: 52
            bridge: links ended by the radio: 53
            bridge: radio events about nothing live: 54
            bridge: radio events not admitted: 55
            gate: times the application left the front: 56
            gate: times it returned: 57
            gate: links ended by the away limit: 58
            gate: pending connects ended by the away limit: 59
            gate: advertisements dropped while away: 60
            gate: other radio events dropped while the links were ended: 61
            gate: radio events while away: 62
            gate: scans started: 63
            gate: scan starts held: 64
            gate: longest time away, in milliseconds: 65
            radio: central manager created in the run: yes
            radio: iOS access when it was created: allowed
            radio: iOS power: not allowed
            radio: write length limit, smallest seen: 66
            radio: write length limit, largest seen: 67
            radio: times the write length limit grew after the first discovery: 68
            radio: descriptor values that were text: 69
            radio: descriptor values that were numbers: 70
            radio: descriptor values that were data: 71
            radio: descriptor values of another kind: 72
            radio: advertisements mapped: 73
            radio: advertisement fields left out: 74
            radio: peripherals evicted from sight: 75
            radio: connects for a peripheral it had not seen: 76
            attribution: connects issued: 77
            attribution: cancels issued: 78
            attribution: connects held for spacing: 79
            attribution: connects held behind an end: 80
            attribution: holds released by the timer: 81
            attribution: connects that adopted a connection: 82
            attribution: connects that adopted a connect in progress: 83
            attribution: connects that adopted an end in progress: 84
            attribution: connects on a peripheral that held nothing: 85
            attribution: connections nobody asked for, ended: 86
            attribution: callbacks no operation owned: 87
            attribution: disconnections while disconnected: 88
            attribution: disconnections while connecting: 89
            attribution: disconnections while connected: 90
            attribution: disconnections while disconnecting: 91
            attribution: disconnections ignored as stale: 92
            attribution: discovery chains started: 93
            attribution: discovery chains held: 94
            attribution: discovery chains abandoned: 95
            attribution: cancels of a connecting peripheral: 96
            attribution: connected after a cancel: 97
            attribution: failed after a cancel: 98
            attribution: disconnected after a cancel: 99
            attribution: nothing after a cancel: 100
            attribution: longest time to a callback after a cancel, in milliseconds: 101
            attribution: failures after a cancel, by class: att 103, connectionFailed 102
            attribution: power leaves: 104
            attribution: connections held at a power leave: 105
            attribution: pending connects held at a power leave: 106
            attribution: disconnections while the power was off: 107
            attribution: failed connects while the power was off: 108
            attributes: ids assigned: 109
            attributes: discoveries refused for ids: 110
            attributes: operations over the limit of a link: 111
            attributes: calls under an id not held: 112
            attributes: answers with no operation: 113
            attributes: rediscoveries in the same order: 114
            attributes: rediscoveries in another order: 115
            attributes: discoveries with the generic access service: 116
            attributes: discoveries with the generic attribute service: 117
            attributes: discoveries with the human interface service: 118
            attributes: reads refused for authentication: 119
            attributes: reads refused for encryption: 120
            attributes: reads that then succeeded: 121
            chains: services left out: 122
            chains: characteristics left out: 123
            chains: descriptors left out: 124
            chains: included services left out: 125
            chains: callbacks nobody waited for: 126
            chains: finished: 127
            chains: failed: 128

            """)
    }
}
