// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing

@testable import AndariumCore

private func guest(_ fields: String) throws -> Guest {
    let json = """
        {"cores":2,"memoryMiB":1536,"capacityGiB":8,"microphone":false,"includeInBackups":false\(fields)}
        """
    return try JSONDecoder().decode(Guest.self, from: Data(json.utf8))
}

private func entry(_ port: Int, proto: String = "tcp", extra: String = "") -> String {
    #"{"protocol":"\#(proto)","androidPort":\#(port),"devicePort":\#(port)\#(extra)}"#
}

struct PortForwardRecordTests {
    @Test func aNewGuestHasNoForwardsAndTheSwitchOn() {
        let guest = Guest(cores: 2, memoryMiB: 1536, capacityGiB: 8)
        #expect(guest.portForwards.isEmpty)
        #expect(guest.portForwardingOn)
    }

    @Test func aRecordRoundTrips() throws {
        let forwards = [
            PortForward(name: "Web", transport: .tcp, androidPort: 8080, devicePort: 18080, otherDevices: true, on: true),
            PortForward(transport: .tcpAndUdp, androidPort: 19132, on: false),
        ]
        var original = Guest(cores: 2, memoryMiB: 1536, capacityGiB: 8)
        original.portForwards = forwards
        original.portForwardingOn = false
        let decoded = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(original))
        #expect(decoded.portForwards == forwards)
        #expect(!decoded.portForwardingOn)
        #expect(decoded == original)
    }

    @Test func aRecordStoredBeforeTheFeatureIsEmptyAndOn() throws {
        let decoded = try guest("")
        #expect(decoded.portForwards.isEmpty)
        #expect(decoded.portForwardingOn)
    }

    // The switch for all.

    @Test func theSwitchReadsWhatIsStored() throws {
        #expect(try guest(#","portForwards":[],"portForwardingOn":true"#).portForwardingOn)
        #expect(try !guest(#","portForwards":[],"portForwardingOn":false"#).portForwardingOn)
    }

    @Test func aMissingSwitchWithTheListPresentReadsOff() throws {
        // Whatever the list holds, damage never opens a forward.
        let open = entry(8080, extra: #","otherDevices":true,"on":true"#)
        #expect(try !guest(#","portForwards":[\#(open)]"#).portForwardingOn)
        #expect(try !guest(#","portForwards":[]"#).portForwardingOn)
        #expect(try !guest(#","portForwards":"junk""#).portForwardingOn)
        #expect(try !guest(#","portForwards":null"#).portForwardingOn)
    }

    @Test func anUnreadableSwitchReadsOff() throws {
        for value in ["\"yes\"", "1", "null", "[]", "{}"] {
            let decoded = try guest(#","portForwards":[],"portForwardingOn":\#(value)"#)
            #expect(!decoded.portForwardingOn, "\(value)")
        }
        // Even with the list missing: a switch that is there and cannot be read is off.
        #expect(try !guest(#","portForwardingOn":"yes""#).portForwardingOn)
    }

    @Test func aSwitchWithNoListIsKept() throws {
        #expect(try !guest(#","portForwardingOn":false"#).portForwardingOn)
        #expect(try guest(#","portForwardingOn":true"#).portForwardingOn)
    }

    // The list, entry by entry.

    @Test func anUnreadableListIsEmpty() throws {
        for value in ["\"junk\"", "5", "{}", "null", "true"] {
            let decoded = try guest(#","portForwards":\#(value),"portForwardingOn":true"#)
            #expect(decoded.portForwards.isEmpty, "\(value)")
        }
    }

    @Test func aDamagedEntryIsDroppedAndTheOthersKept() throws {
        let list = [
            entry(8080), "7", #""text""#, "null", #"{"protocol":"sctp","androidPort":80}"#,
            #"{"protocol":"tcp","androidPort":"eighty"}"#, #"{"protocol":"tcp"}"#, entry(9090),
        ].joined(separator: ",")
        let decoded = try guest(#","portForwards":[\#(list)],"portForwardingOn":true"#)
        #expect(decoded.portForwards.map(\.androidPort) == [8080, 9090])
    }

    @Test func missingFieldsNeverWidenOrTurnAForwardOn() throws {
        let minimal = #"{"protocol":"udp","androidPort":53}"#
        let decoded = try guest(#","portForwards":[\#(minimal)],"portForwardingOn":true"#).portForwards
        #expect(decoded.count == 1)
        let forward = try #require(decoded.first)
        #expect(forward.name.isEmpty)
        #expect(!forward.otherDevices)
        #expect(!forward.on)
        #expect(forward.devicePort == 53)
        #expect(forward.transport == .udp)
    }

    @Test func damagedFlagsAndNamesReadAsNoneOffAndOff() throws {
        let damaged = entry(8080, extra: #","name":5,"otherDevices":"yes","on":1"#)
        let forward = try #require(try guest(#","portForwards":[\#(damaged)],"portForwardingOn":true"#).portForwards.first)
        #expect(forward.name.isEmpty && !forward.otherDevices && !forward.on)
    }

    @Test func unknownFieldsAreIgnored() throws {
        let extra = entry(8080, extra: #","on":true,"color":"red","nested":{"a":[1,2]}"#)
        let forward = try #require(try guest(#","portForwards":[\#(extra)],"portForwardingOn":true"#).portForwards.first)
        #expect(forward.on && forward.androidPort == 8080)
    }

    @Test func portsOutOfRangeAreDropped() throws {
        let list = [entry(0), entry(65536), entry(-1), #"{"protocol":"tcp","androidPort":80,"devicePort":0}"#, entry(1), entry(65535)]
        let decoded = try guest(#","portForwards":[\#(list.joined(separator: ","))],"portForwardingOn":true"#)
        #expect(decoded.portForwards.map(\.androidPort) == [1, 65535])
    }

    @Test func tcpOnThePortAdbOverNetworkKeepsIsDropped() throws {
        let list = [entry(5555), entry(5555, proto: "tcpAndUdp"), entry(5555, proto: "udp"), entry(6000)]
        let decoded = try guest(#","portForwards":[\#(list.joined(separator: ","))],"portForwardingOn":true"#)
        #expect(decoded.portForwards.map(\.transport) == [.udp, .tcp])
        #expect(decoded.portForwards.map(\.devicePort) == [5555, 6000])
    }

    @Test func aDuplicateOfAnEarlierEntryIsDropped() throws {
        // The same protocol and port on this device; "TCP and UDP" claims both.
        let list = [
            entry(8080), entry(8080), entry(8080, proto: "udp"), entry(8080, proto: "tcpAndUdp"),
            // A second UDP forward to one port in Android.
            #"{"protocol":"udp","androidPort":9000,"devicePort":9001}"#, #"{"protocol":"udp","androidPort":9000,"devicePort":9002}"#,
            #"{"protocol":"tcp","androidPort":9000,"devicePort":9003}"#,
        ]
        let decoded = try guest(#","portForwards":[\#(list.joined(separator: ","))],"portForwardingOn":true"#)
        #expect(decoded.portForwards.map(\.devicePort) == [8080, 8080, 9001, 9003])
        #expect(decoded.portForwards.map(\.transport) == [.tcp, .udp, .udp, .tcp])
    }

    @Test func twoEntriesOfOneIdentityKeepTheFirstValidOne() throws {
        let id = "6B3F1D2C-0000-4000-8000-0000000000A1"
        let list = [
            #"{"id":"\#(id)","protocol":"tcp","androidPort":80,"devicePort":8080}"#,
            #"{"id":"\#(id)","protocol":"tcp","androidPort":81,"devicePort":8081}"#,
            #"{"id":"\#(id)","protocol":"tcp","androidPort":82,"devicePort":8082}"#,
            entry(9090),
        ]
        let decoded = try guest(#","portForwards":[\#(list.joined(separator: ","))],"portForwardingOn":true"#)
        #expect(decoded.portForwards.map(\.devicePort) == [8080, 9090])
        #expect(Set(decoded.portForwards.map(\.id)).count == 2)

        // An entry that is not valid holds no identity: the first valid one is kept.
        let invalidFirst = [
            #"{"id":"\#(id)","protocol":"tcp","androidPort":0,"devicePort":8080}"#,
            #"{"id":"\#(id)","protocol":"tcp","androidPort":81,"devicePort":8081}"#,
        ]
        let later = try guest(#","portForwards":[\#(invalidFirst.joined(separator: ","))],"portForwardingOn":true"#)
        #expect(later.portForwards.map(\.devicePort) == [8081])
    }

    @Test func theSeventeenthAndLaterAreDropped() throws {
        let list = (1...20).map { entry(7000 + $0) }.joined(separator: ",")
        let decoded = try guest(#","portForwards":[\#(list)],"portForwardingOn":true"#)
        #expect(decoded.portForwards.count == 16)
        #expect(decoded.portForwards.last?.androidPort == 7016)
    }

    @Test func aGuestWithDamageSavesAgainCleaned() throws {
        let decoded = try guest(#","portForwards":["junk",\#(entry(8080, extra: #","on":true"#))],"portForwardingOn":true"#)
        let saved = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(decoded))
        #expect(saved.portForwards == decoded.portForwards)
        let text = try #require(String(data: JSONEncoder().encode(decoded), encoding: .utf8))
        #expect(!text.contains("junk"))
        #expect(text.contains("portForwardingOn"))
    }

    @Test func anEntryWithoutAnIdGetsOne() throws {
        let forward = try #require(try guest(#","portForwards":[\#(entry(8080))],"portForwardingOn":true"#).portForwards.first)
        let again = try JSONDecoder().decode(PortForward.self, from: JSONEncoder().encode(forward))
        #expect(again.id == forward.id)
    }

    @Test func erasingKeepsTheForwardsAndTheSwitch() {
        var guest = Guest(cores: 2, memoryMiB: 1536, capacityGiB: 8)
        guest.portForwards = [PortForward(androidPort: 8080)]
        guest.portForwardingOn = false
        #expect(guest.erased.portForwards == guest.portForwards)
        #expect(!guest.erased.portForwardingOn)
    }
}

struct PortForwardRulesTests {
    private func forward(
        _ port: Int, device: Int? = nil, _ transport: PortForwardTransport = .tcp, name: String = ""
    ) -> PortForward {
        PortForward(name: name, transport: transport, androidPort: port, devicePort: device)
    }

    @Test func portsAreOneToSixtyFiveThousandFiveHundredThirtyFive() {
        for port in [1, 80, 65535] { #expect(PortForwardRules.refusal(of: forward(port), among: []) == nil) }
        for port in [0, -3, 65536] {
            #expect(PortForwardRules.refusal(of: forward(port, device: 80), among: []) == .portRange(.androidPort))
            #expect(PortForwardRules.refusal(of: forward(80, device: port), among: []) == .portRange(.devicePort))
        }
    }

    @Test func tcpOnPort5555IsReservedButUdpIsNot() {
        #expect(PortForwardRules.refusal(of: forward(80, device: 5555), among: []) == .reservedPort)
        #expect(PortForwardRules.refusal(of: forward(80, device: 5555, .tcpAndUdp), among: []) == .reservedPort)
        #expect(PortForwardRules.refusal(of: forward(80, device: 5555, .udp), among: []) == nil)
        // The port in Android is free to be 5555.
        #expect(PortForwardRules.refusal(of: forward(5555, device: 8000), among: []) == nil)
    }

    @Test func oneForwardForEachProtocolAndPortOnThisDevice() {
        let web = forward(8080, name: "Web")
        #expect(
            PortForwardRules.refusal(of: forward(9000, device: 8080), among: [web])
                == .deviceTaken(name: "Web", transport: .tcp, port: 8080))
        #expect(PortForwardRules.refusal(of: forward(9000, device: 8080, .udp), among: [web]) == nil)
        // "TCP and UDP" claims both.
        #expect(
            PortForwardRules.refusal(of: forward(9000, device: 8080, .udp), among: [forward(8080, .tcpAndUdp, name: "Game")])
                == .deviceTaken(name: "Game", transport: .udp, port: 8080))
        #expect(
            PortForwardRules.refusal(of: forward(9000, device: 8080, .tcpAndUdp), among: [web])
                == .deviceTaken(name: "Web", transport: .tcp, port: 8080))
        // An unnamed forward is named by its port.
        #expect(
            PortForwardRules.refusal(of: forward(9000, device: 8080), among: [forward(8080)])
                == .deviceTaken(name: "Port 8080", transport: .tcp, port: 8080))
    }

    @Test func aForwardThatIsOffStillHoldsItsPort() {
        let off = forward(8080, name: "Web").with(on: false)
        #expect(PortForwardRules.refusal(of: forward(9000, device: 8080), among: [off]) != nil)
    }

    @Test func oneUdpForwardForEachPortInAndroid() {
        let first = forward(9000, device: 9001, .udp, name: "Voice")
        #expect(
            PortForwardRules.refusal(of: forward(9000, device: 9002, .udp), among: [first])
                == .androidUDPTaken(name: "Voice", port: 9000))
        #expect(
            PortForwardRules.refusal(of: forward(9000, device: 9002, .tcpAndUdp), among: [first])
                == .androidUDPTaken(name: "Voice", port: 9000))
        // TCP to the same port in Android is fine, and so is another UDP port.
        #expect(PortForwardRules.refusal(of: forward(9000, device: 9002, .tcp), among: [first]) == nil)
        #expect(PortForwardRules.refusal(of: forward(9001, device: 9002, .udp), among: [first]) == nil)
    }

    @Test func aForwardIsNotRefusedBecauseOfItself() {
        let web = forward(8080, name: "Web")
        #expect(PortForwardRules.refusal(of: web, among: [web]) == nil)
    }

    @Test func aGuestHasSixteenAtMost() {
        let sixteen = (1...16).map { forward(7000 + $0) }
        #expect(PortForwardRules.refusal(of: forward(8000), among: sixteen, isNew: true) == .limit)
        #expect(PortForwardRules.refusal(of: forward(8000), among: Array(sixteen.dropLast()), isNew: true) == nil)
        // Editing one of the sixteen is no new forward.
        #expect(PortForwardRules.refusal(of: sixteen[0], among: sixteen) == nil)
    }
}

struct PortForwardWordsTests {
    @Test func theCheckWordsAreTheApprovedOnes() {
        #expect(PortForwardWords.refusal(.portRange(.androidPort)) == "Enter a port from 1 to 65535.")
        #expect(PortForwardWords.refusal(.portRange(.devicePort)) == "Enter a port from 1 to 65535.")
        #expect(PortForwardWords.refusal(.reservedPort) == "Port 5555 is reserved for ADB over network.")
        #expect(
            PortForwardWords.refusal(.deviceTaken(name: "Web server", transport: .tcp, port: 8080))
                == "\u{201C}Web server\u{201D} already uses TCP port 8080 on this device.")
        #expect(
            PortForwardWords.refusal(.androidUDPTaken(name: "Voice", port: 9000))
                == "\u{201C}Voice\u{201D} already forwards UDP to port 9000 in Android.")
        #expect(PortForwardWords.refusal(.limit) == "You can have up to 16 forwards.")
    }

    @Test func theReasonsAreTheApprovedOnes() {
        #expect(PortForwardWords.reason(.inUse(.tcp), devicePort: 2222) == "TCP port 2222 is already in use on this device.")
        #expect(PortForwardWords.reason(.inUse(.udp), devicePort: 53) == "UDP port 53 is already in use on this device.")
        #expect(PortForwardWords.reason(.notAllowed(.tcp), devicePort: 80) == "iOS does not let apps use TCP port 80.")
        #expect(PortForwardWords.reason(.waitingForResume, devicePort: 53) == "Waiting for Android to resume.")
        #expect(PortForwardWords.reason(.other(.udp), devicePort: 19132) == "UDP port 19132 could not be opened.")
    }

    @Test func portsAreWrittenWithoutGrouping() {
        #expect(PortForwardWords.unnamed(port: 19132) == "Port 19132")
        #expect(PortForwardWords.reason(.inUse(.tcp), devicePort: 65535) == "TCP port 65535 is already in use on this device.")
        let forward = PortForward(transport: .tcp, androidPort: 8080, devicePort: 18080)
        #expect(PortForwardWords.rule(forward) == "TCP 18080 \u{2192} 8080")
    }

    @Test func theRuleLineAndItsSpokenForm() {
        let tcp = PortForward(transport: .tcp, androidPort: 8080)
        let udp = PortForward(transport: .udp, androidPort: 27015, devicePort: 1053)
        let both = PortForward(transport: .tcpAndUdp, androidPort: 19132)
        #expect(PortForwardWords.rule(tcp) == "TCP 8080 \u{2192} 8080")
        #expect(PortForwardWords.rule(udp) == "UDP 1053 \u{2192} 27015")
        #expect(PortForwardWords.rule(both) == "TCP+UDP 19132 \u{2192} 19132")
        #expect(PortForwardWords.spokenRule(tcp) == "TCP, port 8080 to port 8080")
        #expect(PortForwardWords.spokenRule(udp) == "UDP, port 1053 to port 27015")
        #expect(PortForwardWords.spokenRule(both) == "TCP and UDP, port 19132 to port 19132")
    }

    @Test func theProtocolNames() {
        #expect(PortForwardTransport.allCases.map(PortForwardWords.protocolName) == ["TCP", "UDP", "TCP and UDP"])
    }

    @Test func theEntryValues() {
        #expect(PortForwardWords.value(.none) == "None")
        #expect(PortForwardWords.value(.off) == "Off")
        #expect(PortForwardWords.value(.on(8)) == "8 on")
        #expect(PortForwardWords.value(.notWorking(1)) == "1 not working")
    }
}

struct PortForwardDraftTests {
    private let stored = PortForward(name: "Web", transport: .tcp, androidPort: 8080, devicePort: 8080, otherDevices: false, on: true)

    @Test func aDraftOfAStoredForwardDiffersFromNothing() {
        let draft = PortForwardDraft(stored)
        #expect(!draft.differs(from: stored))
        #expect(draft.devicePortText.isEmpty, "a port equal to Android's shows as Same")
        #expect(PortForwardDraft(PortForward(androidPort: 8080, devicePort: 18080)).devicePortText == "18080")
    }

    @Test func eachFieldMakesTheDraftDiffer() {
        var draft = PortForwardDraft(stored)
        draft.name = "Web server"
        #expect(draft.differs(from: stored))
        draft = PortForwardDraft(stored)
        draft.transport = .udp
        #expect(draft.differs(from: stored))
        draft = PortForwardDraft(stored)
        draft.androidPortText = "8090"
        #expect(draft.differs(from: stored))
        draft = PortForwardDraft(stored)
        draft.devicePortText = "9000"
        #expect(draft.differs(from: stored))
        draft = PortForwardDraft(stored)
        draft.otherDevices = true
        #expect(draft.differs(from: stored))
    }

    @Test func theSamePortTypedOutIsNoChange() {
        var draft = PortForwardDraft(stored)
        draft.devicePortText = "8080"
        #expect(!draft.differs(from: stored))
        draft.devicePortText = " "
        #expect(!draft.differs(from: stored))
        draft.name = "  Web  "
        #expect(!draft.differs(from: stored), "the name is kept trimmed")
    }

    @Test func aPortThatCannotBeReadDiffersAndIsRefused() {
        var draft = PortForwardDraft(stored)
        draft.androidPortText = ""
        #expect(draft.differs(from: stored))
        #expect(!draft.canAdd)
        #expect(draft.resolve(editing: stored, among: []) == .failure(.portRange(.androidPort)))
        draft.androidPortText = "80x"
        #expect(draft.resolve(editing: stored, among: []) == .failure(.portRange(.androidPort)))
        draft.androidPortText = "8080"
        draft.devicePortText = "70000"
        #expect(draft.resolve(editing: stored, among: []) == .failure(.portRange(.devicePort)))
    }

    @Test func anEmptyPortOnThisDeviceMeansTheSame() throws {
        var draft = PortForwardDraft()
        draft.androidPortText = "8080"
        let forward = try draft.resolve(editing: nil, among: []).get()
        #expect(forward.devicePort == 8080 && forward.androidPort == 8080)
        #expect(forward.on && !forward.otherDevices && forward.transport == .tcp)
        draft.androidPortText = "9000"
        #expect(try draft.resolve(editing: nil, among: []).get().devicePort == 9000)
    }

    @Test func addNeedsAValidPortInAndroid() {
        var draft = PortForwardDraft()
        #expect(!draft.canAdd)
        for text in ["0", "65536", "abc", "-1"] {
            draft.androidPortText = text
            #expect(!draft.canAdd, "\(text)")
        }
        for text in ["1", "65535", " 8080 "] {
            draft.androidPortText = text
            #expect(draft.canAdd, "\(text)")
        }
    }

    @Test func aResolvedEditKeepsTheIdentityAndTheSwitch() throws {
        let off = stored.with(on: false)
        var draft = PortForwardDraft(off)
        draft.name = "  Site "
        draft.androidPortText = "8090"
        let edited = try draft.resolve(editing: off, among: [off]).get()
        #expect(edited.id == off.id)
        #expect(!edited.on)
        #expect(edited.name == "Site")
        // An empty port on this device is "Same": it follows the port in Android.
        #expect(edited.androidPort == 8090 && edited.devicePort == 8090)
    }

    @Test func theChecksRunAtResolveTime() {
        let other = PortForward(name: "Web server", transport: .tcp, androidPort: 8080)
        var draft = PortForwardDraft()
        draft.androidPortText = "8080"
        #expect(
            draft.resolve(editing: nil, among: [other])
                == .failure(.deviceTaken(name: "Web server", transport: .tcp, port: 8080)))
        draft.devicePortText = "5555"
        #expect(draft.resolve(editing: nil, among: [other]) == .failure(.reservedPort))
        let voice = PortForward(name: "Voice", transport: .udp, androidPort: 9000, devicePort: 9001)
        draft.transport = .udp
        draft.androidPortText = "9000"
        draft.devicePortText = "9002"
        #expect(draft.resolve(editing: nil, among: [voice]) == .failure(.androidUDPTaken(name: "Voice", port: 9000)))
        let sixteen = (1...16).map { PortForward(androidPort: 7000 + $0) }
        draft.transport = .tcp
        draft.androidPortText = "8000"
        draft.devicePortText = ""
        #expect(draft.resolve(editing: nil, among: sixteen) == .failure(.limit))
    }

    @Test func aNameAloneNeverRestartsAForward() {
        var draft = PortForwardDraft(stored)
        draft.name = "Site"
        #expect(draft.differs(from: stored) && !draft.restarts(stored) && draft.isNameOnly(stored))
        for change in [
            { (draft: inout PortForwardDraft) in draft.transport = .tcpAndUdp },
            { (draft: inout PortForwardDraft) in draft.androidPortText = "81" },
            { (draft: inout PortForwardDraft) in draft.devicePortText = "82" },
            { (draft: inout PortForwardDraft) in draft.otherDevices = true },
        ] {
            var changed = PortForwardDraft(stored)
            change(&changed)
            #expect(changed.restarts(stored) && !changed.isNameOnly(stored))
        }
    }

    @Test func turningOnWaitsAndTurningOffIsNotAPendingTurnOn() {
        var draft = PortForwardDraft(stored)
        draft.otherDevices = true
        #expect(draft.turnsOnOtherDevices(from: stored))
        let open = stored.with(otherDevices: true)
        #expect(!PortForwardDraft(open).turnsOnOtherDevices(from: open))
        var narrowed = PortForwardDraft(open)
        narrowed.otherDevices = false
        #expect(!narrowed.turnsOnOtherDevices(from: open))
    }

    @Test func restartsComparesPortsProtocolAndAudience() {
        #expect(!stored.restarts(becoming: stored.with(on: false)))
        var renamed = stored
        renamed.name = "Other"
        #expect(!stored.restarts(becoming: renamed))
        #expect(stored.restarts(becoming: stored.with(otherDevices: true)))
    }
}

struct PortForwardSummaryTests {
    private func forwards(_ specs: [(open: Bool, on: Bool)]) -> [PortForward] {
        specs.enumerated().map { PortForward(androidPort: 8000 + $0.offset, otherDevices: $0.element.open, on: $0.element.on) }
    }

    private func listening(_ forwards: [PortForward]) -> [UUID: PortForwardState] {
        Dictionary(uniqueKeysWithValues: forwards.map { ($0.id, $0.on ? PortForwardState.listening : .notServed) })
    }

    @Test func noForwardIsNone() {
        let summary = PortForwardSummary(forwards: [], allOn: true, states: [:])
        #expect(summary.value == .none && summary.audience == nil)
    }

    @Test func theSwitchForAllOffOrNoneOnIsOffWithNoSecondLine() {
        let some = forwards([(true, true), (false, true)])
        #expect(PortForwardSummary(forwards: some, allOn: false, states: listening(some)).value == .off)
        #expect(PortForwardSummary(forwards: some, allOn: false, states: listening(some)).audience == nil)
        let noneOn = forwards([(true, false), (false, false)])
        let summary = PortForwardSummary(forwards: noneOn, allOn: true, states: listening(noneOn))
        #expect(summary.value == .off && summary.audience == nil)
    }

    @Test func forwardsOnAreCountedAndLineAACountsThoseOpenAndListening() {
        let some = forwards([(true, true), (true, true), (false, true), (true, false)])
        let summary = PortForwardSummary(forwards: some, allOn: true, states: listening(some))
        #expect(summary.value == .on(3))
        #expect(summary.audience == .openToOthers(2))
    }

    @Test func noneOpenIsThisDeviceOnly() {
        let some = forwards([(false, true), (false, true)])
        #expect(PortForwardSummary(forwards: some, allOn: true, states: listening(some)).audience == .thisDeviceOnly)
    }

    @Test func aForwardThatDoesNotListenCountsAsNotWorkingAndNotAsOpen() {
        let some = forwards([(true, true), (true, true), (false, true)])
        var states = listening(some)
        states[some[1].id] = .failed(.inUse(.tcp))
        let summary = PortForwardSummary(forwards: some, allOn: true, states: states)
        #expect(summary.value == .notWorking(1))
        #expect(summary.audience == .openToOthers(1))
    }

    @Test func aForwardWaitingForAResumeIsNotWorkingAndNotOpenToOthers() {
        let some = forwards([(true, true), (true, true), (false, true)])
        var states = listening(some)
        states[some[1].id] = .failed(.inUse(.tcp))
        states[some[0].id] = .failed(.waitingForResume)
        let summary = PortForwardSummary(forwards: some, allOn: true, states: states)
        #expect(summary.value == .notWorking(2))
        #expect(summary.audience == .thisDeviceOnly)
    }

    @Test func aFailureOfAForwardThatIsOffIsNotCounted() {
        let some = forwards([(false, false), (false, true)])
        var states = listening(some)
        states[some[0].id] = .failed(.inUse(.tcp))
        #expect(PortForwardSummary(forwards: some, allOn: true, states: states).value == .on(1))
    }

    @Test func theStatusShowsAFailureOnlyForAForwardThatIsOnWhileTheSwitchForAllIsOn() {
        let forward = PortForward(androidPort: 2222)
        let failed = PortForwardState.failed(.inUse(.tcp))
        #expect(PortForwardStatus(forward: forward, state: failed, allOn: true).failure == .inUse(.tcp))
        #expect(PortForwardStatus(forward: forward, state: failed, allOn: false).failure == nil)
        #expect(PortForwardStatus(forward: forward.with(on: false), state: failed, allOn: true).failure == nil)
        #expect(PortForwardStatus(forward: forward, state: .listening, allOn: true).failure == nil)
    }

    @Test func aForwardIsServedUnlessItWaitsForAResumeOrIsNotServed() {
        #expect(PortForwardState.listening.isServed)
        #expect(PortForwardState.failed(.inUse(.tcp)).isServed)
        #expect(!PortForwardState.failed(.waitingForResume).isServed)
        #expect(!PortForwardState.notServed.isServed)
    }
}

struct PortForwardAddressTests {
    private let forward = PortForward(androidPort: 8080, devicePort: 18080)

    @Test func thisDeviceOnlyShowsTheLoopbackAddressAlone() {
        for wifi in ["198.51.100.23", nil] {
            let address = PortForwardAddress(forward, wifi: wifi)
            #expect(address.primary == "127.0.0.1:18080")
            #expect(address.onThisDevice == nil)
            #expect(address.copyItems == ["127.0.0.1:18080"])
        }
    }

    @Test func otherDevicesOnWifiShowTheWifiAddressAndTheLoopbackBeneath() {
        let address = PortForwardAddress(forward.with(otherDevices: true), wifi: "198.51.100.23")
        #expect(address.primary == "198.51.100.23:18080")
        #expect(address.onThisDevice == "127.0.0.1:18080")
        #expect(address.copyItems == ["198.51.100.23:18080", "127.0.0.1:18080"])
    }

    @Test func otherDevicesWithoutWifiShowTheLoopbackAddress() {
        let address = PortForwardAddress(forward.with(otherDevices: true), wifi: nil)
        #expect(address.primary == "127.0.0.1:18080" && address.onThisDevice == nil)
    }

    @Test func theListFooterExplainsTheMarkOnlyWhenAForwardCarriesIt() {
        let plain = [forward]
        let open = [forward, forward.with(otherDevices: true)]
        #expect(PortForwardListFooter.lines(forwards: plain, wifi: "198.51.100.23").isEmpty)
        #expect(PortForwardListFooter.lines(forwards: open, wifi: "198.51.100.23") == [.markOnWifi("198.51.100.23")])
        #expect(PortForwardListFooter.lines(forwards: open, wifi: nil) == [.markWithoutWifi])
    }

    @Test func theListFooterNamesTheLimit() {
        let full = (1...16).map { PortForward(androidPort: 7000 + $0, otherDevices: $0 == 1) }
        #expect(PortForwardListFooter.lines(forwards: full, wifi: nil) == [.markWithoutWifi, .atLimit])
        var plain = full
        plain[0].otherDevices = false
        #expect(PortForwardListFooter.lines(forwards: plain, wifi: nil) == [.atLimit])
        #expect(PortForwardListFooter.lines(forwards: Array(full.dropLast(2)), wifi: nil) == [.markWithoutWifi])
    }

    @MainActor
    @Test func theAddressFollowsEveryReportOfThePathSource() {
        let source = ScriptedNetworkPathSource()
        let watcher = NetworkAccessWatcher(source: source)
        var wifi: String? = "198.51.100.23"
        var shown: [String] = []
        let open = forward.with(otherDevices: true)
        watcher.reported = { shown.append(PortForwardAddress(open, wifi: wifi).primary) }
        watcher.setWanted(true)
        source.send(NetworkPathReport(status: .satisfied))
        // The Wi-Fi address is lost under a path whose notice does not change.
        wifi = nil
        source.send(NetworkPathReport(status: .satisfied))
        wifi = "198.51.100.23"
        source.send(NetworkPathReport(status: .satisfied))
        #expect(shown == ["198.51.100.23:18080", "127.0.0.1:18080", "198.51.100.23:18080"])
        watcher.setWanted(false)
        source.send(NetworkPathReport(status: .satisfied))
        #expect(shown.count == 3, "nothing is reported after a stop")
    }
}
