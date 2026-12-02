// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// What the bridge admits from a radio that talks a lot: events that are not state are bounded where they come in,
/// and state (a connect result, a disconnect) is never lost behind them.
struct BluetoothBridgeAdmissionTests {
    /// A radio that floods the bridge from inside its own calls, as a radio that breaks the seam's contract may.
    private final class FloodingRadio: BluetoothRadio {
        weak var events: (any BluetoothRadioEvents)?
        var floodBeforeConnect = 0
        /// What the radio says from inside a connect and from inside a discovery.
        var insideConnect: ((PeerKey, RadioOperation) -> Void)?
        /// What the radio says from inside a connect, after the result it gave.
        var afterConnect: ((PeerKey, RadioOperation) -> Void)?
        var insideDiscover: ((PeerKey, RadioOperation) -> Void)?
        /// What the radio says from inside a scan change, and the scan changes it was asked for.
        var insideScan: ((Bool) -> Void)?
        private(set) var scans: [Bool] = []
        /// The operation of the latest connect asked.
        private(set) var lastConnect: RadioOperation?

        func radioNeeded() {}
        func setScanning(_ on: Bool, allowDuplicates: Bool) {
            scans.append(on)
            insideScan?(on)
        }
        func connect(_ peer: PeerKey, _ operation: RadioOperation) {
            lastConnect = operation
            for number in 0..<floodBeforeConnect {
                events?.radioAdvertisement(Advertisement(peer: PeerKey(bytes: [UInt8(number & 0xff), UInt8(number >> 8), 7])))
            }
            insideConnect?(peer, operation)
            events?.radioConnected(peer, operation)
            afterConnect?(peer, operation)
        }
        func cancelConnect(_ peer: PeerKey, _ operation: RadioOperation) {}
        func disconnect(_ peer: PeerKey, _ operation: RadioOperation) {}
        func discover(_ peer: PeerKey, _ operation: RadioOperation) { insideDiscover?(peer, operation) }
        func read(_ peer: PeerKey, _ attribute: AttributeID) {}
        func write(_ peer: PeerKey, _ attribute: AttributeID, _ value: [UInt8], withResponse: Bool) {}
        func setNotify(_ peer: PeerKey, _ characteristic: AttributeID, _ on: Bool) {}
        func readRSSI(_ peer: PeerKey) {}
        func canSendWriteWithoutResponse(_ peer: PeerKey) -> Bool { false }
        func maximumWriteLength(_ peer: PeerKey, withResponse: Bool) -> Int { 0 }
    }

    private final class RecordingEvents: HciLinkEvents {
        var connected: [HciConnectAttempt] = []
        var reports = 0
        var addresses: [HciAddress] = []
        var disconnected: [UInt16] = []
        /// The handle the next connection gets, if the test wants a link.
        var handle: UInt16?
        var acl: [(handle: UInt16, pdu: [UInt8])] = []
        func linkAdvertisement(_ report: HciAdvertisingReport) {
            reports += 1
            addresses.append(report.address)
        }
        func linkConnected(_ attempt: HciConnectAttempt) -> UInt16? {
            connected.append(attempt)
            return handle
        }
        func linkConnectFailed(_ attempt: HciConnectAttempt) {}
        func linkDisconnected(handle: UInt16, reason: UInt8) { disconnected.append(handle) }
        func linkACL(handle: UInt16, pdu: [UInt8]) -> Bool {
            acl.append((handle, pdu))
            return true
        }
        func linkReleaseCredit(handle: UInt16) {}
        func linkRSSI(handle: UInt16, rssi: Int8) {}
    }

    private func make(clock: @escaping () -> UInt64 = { 0 }) -> (BluetoothBridge, FloodingRadio, RecordingEvents, run: () -> Void) {
        var posts: [() -> Void] = []
        let radio = FloodingRadio()
        let bridge = BluetoothBridge(radio: radio, salt: BridgeRig.salt, clock: clock, post: { posts.append($0) })
        let recorder = RecordingEvents()
        bridge.events = recorder
        radio.events = bridge
        bridge.radioPower(.on)
        return (bridge, radio, recorder, { while !posts.isEmpty { posts.removeFirst()() } })
    }

    @Test func aConnectResultBehindAFloodOfAdvertisementsFromInsideTheConnectIsStillTold() {
        let (bridge, radio, recorder, run) = make()
        let peer = PeerKey(bytes: [1, 2, 3])
        bridge.radioAdvertisement(Advertisement(peer: peer))
        run()
        radio.floodBeforeConnect = 5000
        #expect(bridge.connect(BridgeRig.address(of: peer), attempt: HciConnectAttempt(raw: 1)))
        run()
        // The state event after the flood was not dropped.
        // The flood past the deferral cap was dropped at the door, and of the rest the reports past the queue's bound.
        #expect(bridge.counters.radioEventsDropped == 5000 - BluetoothLimits.queuedAdvertisementReports)
        // (one more report than the queue holds: the peer heard before the flood)
        #expect(recorder.reports == BluetoothLimits.queuedAdvertisementReports + 1)
        #expect(recorder.connected == [HciConnectAttempt(raw: 1)])
    }

    @Test func advertisementReportsWaitingForThePostAreBounded() {
        var posts: [() -> Void] = []
        let radio = FloodingRadio()
        let bridge = BluetoothBridge(radio: radio, salt: BridgeRig.salt, clock: { 0 }, post: { posts.append($0) })
        let recorder = RecordingEvents()
        bridge.events = recorder
        radio.events = bridge
        bridge.radioPower(.on)
        // The posted work does not run while the radio keeps talking.
        for _ in 0..<5000 { bridge.radioAdvertisement(Advertisement(peer: PeerKey(bytes: [9, 9, 9]))) }
        #expect(bridge.counters.radioEventsDropped == 5000 - BluetoothLimits.queuedAdvertisementReports)
        #expect(bridge.memoryUse < 64 * 1024)
        while !posts.isEmpty { posts.removeFirst()() }
        #expect(recorder.reports == BluetoothLimits.queuedAdvertisementReports)
        // Once the posted work has run, reports are admitted again.
        bridge.radioAdvertisement(Advertisement(peer: PeerKey(bytes: [9, 9, 9])))
        while !posts.isEmpty { posts.removeFirst()() }
        #expect(recorder.reports == BluetoothLimits.queuedAdvertisementReports + 1)
    }

    // MARK: Reports and resets

    private func advertise(_ rig: BridgeRig, _ key: PeerKey, times: Int = 1) {
        for _ in 0..<times { rig.bridge.radioAdvertisement(Advertisement(peer: key, rssi: -40, localName: "Ad")) }
    }

    @Test func aResetThatDiscardsPostedReportsReleasesTheirReservations() {
        let cap = BluetoothLimits.queuedAdvertisementReports
        // A burst as long as the bound waits for the post when the guest's Reset arrives, by either way of resetting.
        for byControllerReset in [true, false] {
            let rig = BridgeRig()
            let key = BridgeRig.key(9)
            advertise(rig, key, times: cap)
            if byControllerReset { rig.send(.command(opcode: 0x0c03, parameters: [])) } else { rig.bridge.reset() }
            rig.settle()
            _ = rig.takeEvents()
            let dropped = rig.bridge.counters.radioEventsDropped
            advertise(rig, key)
            rig.settle()
            #expect(rig.bridge.counters.radioEventsDropped == dropped)
        }
    }

    @Test func fewReportsWaitingAtEachOfManyResetsDoNotAddUp() {
        let rig = BridgeRig()
        let key = BridgeRig.key(9)
        for cycle in 0..<86 {
            advertise(rig, key, times: 3)
            if cycle % 2 == 0 {
                rig.send(.command(opcode: 0x0c03, parameters: []))
            } else {
                rig.send(.control(.closed, body: []))
                rig.send(.control(.open, body: []))
            }
            rig.settle()
        }
        _ = rig.takeEvents()
        let dropped = rig.bridge.counters.radioEventsDropped
        for _ in 0..<5 {
            advertise(rig, key)
            rig.settle()
        }
        #expect(rig.bridge.counters.radioEventsDropped == dropped)
    }

    @Test func theSightingOfAPeerAPendingConnectWaitsForReachesItWhateverTheReportQueueHolds() {
        let rig = BridgeRig()
        // A peer the guest remembers but the bridge never heard: the connect waits for its sighting, and the scan
        // that learns it is all the radio is asked for.
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(1)), heard: false)
        box.present = false
        _ = rig.takeEvents()
        rig.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key))))
        rig.settle()
        #expect(rig.radio.calls.contains(.scanning(true, allowDuplicates: false)))
        #expect(!rig.radio.calls.contains(.connect(box.key)))
        // The report queue is full of other peers when the wanted one is heard.
        for number in 0..<BluetoothLimits.queuedAdvertisementReports {
            rig.bridge.radioAdvertisement(Advertisement(peer: PeerKey(bytes: [UInt8(number & 0xff), UInt8(number >> 8), 5])))
        }
        box.present = true
        rig.bridge.radioAdvertisement(Advertisement(peer: box.key, localName: "Box"))
        // The sighting is state: it was not dropped, and a repeat of it is data again.
        #expect(rig.bridge.counters.radioEventsDropped == 0)
        rig.settle()
        #expect(rig.radio.calls.contains(.connect(box.key)))
        #expect(rig.takeEvents().compactMap(BridgeRig.connectionHandle).count == 1)
    }

    @Test func repeatedSightingsOfAWantedPeerBeyondTheFirstFaceTheReportBound() {
        let rig = BridgeRig()
        let box = rig.add(ScriptedPeripheral.box(key: BridgeRig.key(1)), heard: false)
        box.present = false
        rig.radio.silent.insert(box.key)
        rig.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: BridgeRig.address(of: box.key))))
        rig.settle()
        let cap = BluetoothLimits.queuedAdvertisementReports
        for _ in 0..<(cap + 100) { rig.bridge.radioAdvertisement(Advertisement(peer: box.key)) }
        // The first is kept apart; of the rest the bound lets `cap` through.
        #expect(rig.bridge.counters.radioEventsDropped == 99)
    }

    // MARK: State is coalesced and what is kept is bounded at the door

    /// A bridge with a link to a peer, the radio talking from inside the calls that the test sets.
    private func linked(clock: @escaping () -> UInt64 = { 0 }) -> (BluetoothBridge, FloodingRadio, RecordingEvents, run: () -> Void, peer: PeerKey) {
        let (bridge, radio, recorder, run) = make(clock: clock)
        let peer = PeerKey(bytes: [1, 2, 3])
        recorder.handle = 0x40
        bridge.radioAdvertisement(Advertisement(peer: peer))
        run()
        #expect(bridge.connect(BridgeRig.address(of: peer), attempt: HciConnectAttempt(raw: 1)))
        run()
        #expect(bridge.linkCount == 1)
        return (bridge, radio, recorder, run, peer)
    }

    private func attRequest(_ bridge: BluetoothBridge, _ pdu: [UInt8]) {
        _ = bridge.sendACL(handle: 0x40, boundary: 2, data: L2capChannel.frame(channel: L2capChannel.att, payload: pdu))
    }

    @Test func aStateEventRepeatedFromInsideACallAddsNothingToWhatWaits() {
        let (bridge, radio, _, run, peer) = linked()
        var inside = 0
        radio.insideDiscover = { peer, operation in
            for _ in 0..<100_000 {
                bridge.radioPower(.on)
                bridge.radioReadyToWriteWithoutResponse(peer)
                bridge.radioConnected(peer, operation)
                bridge.radioDisconnected(peer, operation, nil)
            }
            inside = bridge.memoryUse
        }
        attRequest(bridge, [0x04, 1, 0, 1, 0])
        #expect(inside > 0 && inside < 64 * 1024)
        run()
    }

    @Test func eventsForPeersTheBridgeHoldsNothingOfAreCountedAndKeepNothing() {
        let (bridge, radio, _, run, _) = linked()
        var inside = 0
        let before = bridge.counters.radioStale
        radio.insideDiscover = { _, operation in
            for number in 0..<10_000 {
                let stranger = PeerKey(bytes: [UInt8(number & 0xff), UInt8(number >> 8), 0xee])
                bridge.radioConnected(stranger, operation)
                bridge.radioDisconnected(stranger, operation, nil)
                bridge.radioReadyToWriteWithoutResponse(stranger)
            }
            inside = bridge.memoryUse
        }
        attRequest(bridge, [0x04, 1, 0, 1, 0])
        #expect(inside > 0 && inside < 64 * 1024)
        run()
        #expect(bridge.counters.radioStale == before + 30_000)
    }

    @Test func discoveryAnswersFromInsideTheDiscoveryKeepOnlyTheLastTableTheLinkWaitsFor() {
        let (bridge, radio, _, run, peer) = linked()
        let huge = AttributeTree.Characteristic(
            id: AttributeID(raw: 2), uuid: BluetoothUUID(short: 0x2a00), properties: 0x02,
            descriptors: [AttributeTree.Descriptor](repeating: .init(id: AttributeID(raw: 1), uuid: BluetoothUUID(short: 0x2901)), count: 100))
        let big = AttributeTree(
            peerName: String(repeating: "N", count: 100_000),
            services: [AttributeTree.Service](
                repeating: AttributeTree.Service(uuid: BluetoothUUID(short: 0x1234), characteristics: [AttributeTree.Characteristic](repeating: huge, count: 5000)),
                count: 500))
        var inside = 0
        radio.insideDiscover = { peer, operation in
            for _ in 0..<200 { bridge.radioDiscovered(peer, operation, .success(big)) }
            // Answers under an operation nobody asked for keep nothing either.
            for number in 0..<200 { bridge.radioDiscovered(peer, RadioOperation(raw: 5_000 + UInt64(number)), .success(big)) }
            inside = bridge.memoryUse
        }
        attRequest(bridge, [0x04, 1, 0, 1, 0])
        #expect(inside > 0 && inside < 512 * 1024)
        run()
        #expect(bridge.counters.radioStale == 200)
        #expect(bridge.counters.tableEntriesOmitted > 0)
        _ = peer
    }

    @Test func theFirstSixtyFourEligibleServicesAreTakenAfterTheReplacedOnesAreSkipped() {
        let rig = BridgeRig()
        let replaced = (0..<3).map { _ in ScriptedPeripheral.Service(uuid: BluetoothUUID(short: 0x1800), characteristics: []) }
        let eligible = (0..<(BluetoothLimits.tableServices + 1)).map { ScriptedPeripheral.Service(uuid: BluetoothUUID(short: UInt16(0x2000 + $0)), characteristics: []) }
        let peripheral = ScriptedPeripheral(key: BridgeRig.key(2), name: "Many", services: replaced + eligible)
        let link = rig.link(peripheral)
        // The services of the peer, from handle 0x0a, one handle each.
        var found: [UInt16] = []
        var start: UInt16 = 0x0a
        while start != 0 {
            guard let answer = rig.request(link.handle, [0x10] + rig.le(start) + rig.le(0xffff) + [0x00, 0x28]), answer[0] == 0x11 else { break }
            let size = Int(answer[1])
            for offset in stride(from: 2, to: answer.count, by: size) { found.append(UInt16(answer[offset]) | UInt16(answer[offset + 1]) << 8) }
            start = (found.last ?? 0xffff) &+ 1
            if start == 0 { break }
        }
        #expect(found.count == BluetoothLimits.tableServices)
        #expect(rig.bridge.counters.tableEntriesOmitted == 1)
    }

    @Test func descriptorsTheTableCutsAreCountedWhereTheTableCountsThem() {
        let rig = BridgeRig()
        let characteristic = ScriptedPeripheral.Characteristic(
            uuid: BluetoothUUID(short: 0x2a99), properties: 0x02, value: [1],
            descriptors: (0..<(BluetoothLimits.descriptorsPerCharacteristic + 1)).map { ScriptedPeripheral.Descriptor(uuid: BluetoothUUID(short: UInt16(0x2900 + $0))) })
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(3), name: "Described", services: [.init(uuid: BluetoothUUID(short: 0x1111), characteristics: [characteristic])])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x04, 1, 0, 1, 0])
        #expect(rig.bridge.counters.tableEntriesOmitted == 1)
    }

    @Test func everyKindOfAnswerRepeatedFromInsideACallAddsNothingToWhatWaits() {
        let (bridge, radio, _, run, _) = linked()
        var inside = 0
        radio.insideDiscover = { peer, _ in
            for number in 0..<100_000 {
                bridge.radioServicesChanged(peer)
                bridge.radioRSSI(peer, -40)
                bridge.radioWrote(peer, AttributeID(raw: UInt32(number)), nil)
                bridge.radioNotifyState(peer, AttributeID(raw: UInt32(number)), nil)
            }
            inside = bridge.memoryUse
        }
        attRequest(bridge, [0x04, 1, 0, 1, 0])
        #expect(inside > 0 && inside < 64 * 1024)
        run()
        // The answers to nothing the link waits for were counted, and kept nothing.
        #expect(bridge.counters.radioStale >= 200_000)
    }

    // MARK: A wanted peer's sighting and the power

    @Test func theSightingOfAWantedPeerIsNotLostToTheBoundOfEventsThatAreNotState() {
        let (bridge, radio, recorder, run) = make()
        let wanted = PeerKey(bytes: [8, 8, 8])
        // The guest's connect waits for a peer the bridge has never heard: the radio is asked to scan.
        radio.insideScan = { _ in
            for number in 0..<(BluetoothLimits.deferredRadioEvents + 100) {
                bridge.radioAdvertisement(Advertisement(peer: PeerKey(bytes: [UInt8(number & 0xff), UInt8(number >> 8), 5])))
            }
            bridge.radioAdvertisement(Advertisement(peer: wanted))
        }
        bridge.setWanted([BridgeRig.address(of: wanted)])
        run()
        #expect(recorder.addresses.contains(BridgeRig.address(of: wanted)))
    }

    @Test func aSightingThatWaitsForAConnectTheGuestCancelledGoesWithItAndKeepsNothingBehind() {
        var posts: [() -> Void] = []
        let radio = FloodingRadio()
        let bridge = BluetoothBridge(radio: radio, salt: BridgeRig.salt, clock: { 0 }, post: { posts.append($0) })
        let recorder = RecordingEvents()
        bridge.events = recorder
        radio.events = bridge
        bridge.radioPower(.on)
        // Create, sighting, cancel, over and over, while the posted work does not run.
        func cycles(_ range: Range<Int>) {
            for number in range {
                let peer = PeerKey(bytes: [UInt8(number & 0xff), UInt8(number >> 8), 6])
                bridge.setWanted([BridgeRig.address(of: peer)])
                bridge.radioAdvertisement(Advertisement(peer: peer))
                bridge.setWanted([])
            }
        }
        cycles(0..<1_000)
        let waiting = bridge.memoryUse
        cycles(1_000..<2_000)
        // What waits for the post does not grow with the connects that were cancelled.
        #expect(bridge.memoryUse <= waiting)
        while !posts.isEmpty { posts.removeFirst()() }
        // Nobody waits for those sightings: none is told.
        #expect(recorder.reports == 0)
    }

    @Test func powerThatLeavesOnAndComesBackInsideACallStillEndsTheLinkAndAsksForTheScanAgain() {
        let (bridge, radio, recorder, run, _) = linked()
        bridge.setScanning(true)
        run()
        #expect(radio.scans == [true])
        radio.insideDiscover = { _, _ in
            bridge.radioPower(.off)
            bridge.radioPower(.on)
        }
        attRequest(bridge, [0x04, 1, 0, 1, 0])
        run()
        // The links ended with the power that left, and what the guest wants was asked again when it returned.
        #expect(recorder.disconnected == [0x40])
        #expect(bridge.linkCount == 0)
        #expect(radio.scans == [true, true])
    }

    @Test func aMatchingDisconnectIsNotReplacedByAnUnknownOne() {
        let (bridge, radio, recorder, run, _) = linked()
        let operation = radio.lastConnect!
        radio.insideDiscover = { peer, _ in
            bridge.radioDisconnected(peer, operation, nil)
            bridge.radioDisconnected(peer, RadioOperation(raw: operation.raw + 1_000), nil)
        }
        attRequest(bridge, [0x04, 1, 0, 1, 0])
        run()
        #expect(recorder.disconnected == [0x40])
        #expect(bridge.linkCount == 0)
    }

    @Test func aLiveConnectResultIsNotReplacedByAnUnknownOneSaidAfterIt() {
        let (bridge, radio, recorder, run) = make()
        let peer = PeerKey(bytes: [4, 5, 6])
        bridge.radioAdvertisement(Advertisement(peer: peer))
        run()
        recorder.handle = 0x41
        radio.afterConnect = { peer, operation in
            bridge.radioConnectFailed(peer, RadioOperation(raw: operation.raw + 1_000), .connectionFailed)
        }
        #expect(bridge.connect(BridgeRig.address(of: peer), attempt: HciConnectAttempt(raw: 2)))
        run()
        #expect(recorder.connected == [HciConnectAttempt(raw: 2)])
        #expect(bridge.linkCount == 1)
    }

    @Test func aDiscoveryResultAfterItsTimeoutIsDroppedBeforeATableIsBuiltFromIt() {
        var now: UInt64 = 0
        let (bridge, radio, _, run, peer) = linked(clock: { now })
        var first: RadioOperation?
        radio.insideDiscover = { _, operation in first = operation }
        attRequest(bridge, [0x04, 1, 0, 1, 0])
        radio.insideDiscover = nil
        // The discovery is given up after its 20 seconds.
        now = BluetoothLimits.discoveryTimeout + 1
        bridge.tick()
        run()
        let huge = AttributeTree.Characteristic(
            id: AttributeID(raw: 2), uuid: BluetoothUUID(short: 0x2a00), properties: 0x02,
            descriptors: [AttributeTree.Descriptor](repeating: .init(id: AttributeID(raw: 1), uuid: BluetoothUUID(short: 0x2901)), count: 100))
        let big = AttributeTree(
            peerName: "Late",
            services: [AttributeTree.Service](
                repeating: AttributeTree.Service(uuid: BluetoothUUID(short: 0x1234), characteristics: [AttributeTree.Characteristic](repeating: huge, count: 2000)),
                count: 60))
        var inside = 0
        // Its result arrives before anything asks again, from inside some call of the radio.
        radio.insideScan = { _ in
            bridge.radioDiscovered(peer, first!, .success(big))
            inside = bridge.memoryUse
        }
        bridge.setScanning(true)
        #expect(inside > 0 && inside < 64 * 1024)
        run()
    }

    // MARK: What is copied of a large tree or value

    @Test func aHugeTreeGivesATableOfTheFirstSixtyFourServicesAndCountsTheRest() {
        let services = (0..<100_000).map { AttributeTree.Service(uuid: BluetoothUUID(short: UInt16(0x2000 + $0 % 0x1000))) }
        let table = AttTable(tree: AttributeTree(peerName: "Many", services: services))
        #expect(table.omitted == 100_000 - BluetoothLimits.tableServices)
        #expect(table.entries.filter(\.isService).count == BluetoothLimits.tableServices + 2)
    }

    @Test func aServiceDataValueThatCannotFitIsDroppedAndCountedWhileOneThatFitsIsKept() {
        let uuid = BluetoothUUID(short: 0xfeaa)
        let huge = Advertisement(
            peer: BridgeRig.key(1), serviceData: [Advertisement.ServiceData(uuid: uuid, data: [UInt8](repeating: 1, count: 1_000_000))])
        let synthesized = Advertising.synthesize(huge)
        #expect(synthesized.dropped == 1)
        #expect(!synthesized.data.contains(0x16) && synthesized.scanResponse.isEmpty)
        let fits = Advertisement(peer: BridgeRig.key(1), serviceData: [Advertisement.ServiceData(uuid: uuid, data: [1, 2, 3])])
        #expect(Advertising.synthesize(fits).dropped == 0)
    }
}
