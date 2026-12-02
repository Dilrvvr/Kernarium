// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// Connections, the accept list, ACL data and its credits, and advertising
/// reports: what the controller does with what the layer below tells it.
struct BluetoothHciLinkTests {
    private func rig() -> BluetoothRig {
        let rig = BluetoothRig()
        rig.setMasks()
        return rig
    }

    private func leEvent(_ events: [BluetoothEvent], _ subevent: UInt8) -> BluetoothEvent? {
        events.first { $0.subevent == subevent }
    }

    private let sourceAddress: [UInt8] = [1, 2, 3, 4, 5, 0xc6]

    // MARK: Create Connection

    @Test func aConnectionCompletesWithTheRequestedParametersAndHandleOne() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(peer)
        let created = rig.command(0x200d, BluetoothRig.createConnection(peer: peer, interval: 0x28, latency: 3, timeout: 0x200))
        #expect(created.count == 1 && created[0].isStatus && created[0].status == 0)
        #expect(rig.layerCalls == [.connect(peer, known: true)])
        let handle = rig.connected(peer)
        #expect(handle == 1)
        let events = rig.events()
        #expect(events.count == 1)
        #expect(
            events[0].parameters == [0x01, 0, 1, 0, 0, peer.type] + peer.bytes + [0x28, 0, 3, 0, 0x00, 0x02, 0])
        #expect(events[0].code == HciEventCode.leMeta)
        #expect(rig.controller.counters.linksOpened == 1)
        // The procedure is over: another create is not refused for one pending.
        #expect(rig.answer(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(2)))?.status == 0)
    }

    @Test func createConnectionRefusesWhatIsOutOfRange() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        func parameters(
            scanInterval: UInt16 = 0x60, scanWindow: UInt16 = 0x30, policy: UInt8 = 0, peerType: UInt8 = 1, own: UInt8 = 0,
            minimum: UInt16 = 0x18, maximum: UInt16 = 0x18, latency: UInt16 = 0, timeout: UInt16 = 0x1f4
        ) -> [UInt8] {
            HciEvents.le16(scanInterval) + HciEvents.le16(scanWindow) + [policy, peerType] + peer.bytes + [own]
                + HciEvents.le16(minimum) + HciEvents.le16(maximum) + HciEvents.le16(latency) + HciEvents.le16(timeout)
                + HciEvents.le16(0) + HciEvents.le16(0)
        }
        #expect(rig.answer(0x200d, parameters(scanInterval: 3))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(scanInterval: 0x4001))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(scanInterval: 0x20, scanWindow: 0x30))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(policy: 2))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(peerType: 2))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(own: 4))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(minimum: 5, maximum: 0x18))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(minimum: 0x20, maximum: 0x18))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(minimum: 0x18, maximum: 0x0c81))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(latency: 500))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(timeout: 9))?.status == 0x12)
        // A timeout that the latency and interval do not fit in.
        #expect(rig.answer(0x200d, parameters(latency: 100, timeout: 0x50))?.status == 0x12)
        #expect(rig.answer(0x200d, parameters(latency: 4, timeout: 0x1f4))?.status == 0)
        #expect(rig.layerCalls.count == 1)
    }

    @Test func oneCreateConnectionPendsAtATimeAndCancelEndsIt() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(peer)
        #expect(rig.answer(0x200e)?.status == 0x0c)
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        #expect(rig.answer(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(2)))?.status == 0x0c)
        rig.link.clearCalls()
        let cancel = rig.command(0x200e)
        #expect(cancel.count == 2)
        #expect(cancel[0].isComplete && cancel[0].status == 0)
        #expect(cancel[1].subevent == 0x01 && cancel[1].parameters[1] == 0x02)
        #expect(rig.layerCalls == [.cancelConnect(peer)])
        // What the radio says after that is not reported.
        #expect(rig.connected(peer) == nil)
        rig.connectFailed(peer)
        #expect(rig.events().isEmpty)
    }

    @Test func aRadioConnectFailureIsRetriedAndTheThirdCompletesWith3ENamingThePeer() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(peer)
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        rig.connectFailed(peer)
        #expect(rig.events().isEmpty)
        rig.advance(milliseconds: 1000)
        rig.connectFailed(peer)
        #expect(rig.events().isEmpty)
        rig.advance(milliseconds: 2000)
        #expect(rig.layerCalls.filter { $0 == .connect(peer, known: true) }.count == 3)
        rig.connectFailed(peer)
        let events = rig.events()
        #expect(events.count == 1 && events[0].parameters[0] == 0x01 && events[0].parameters[1] == 0x3e)
        #expect(Array(events[0].parameters[6..<12]) == peer.bytes)
        #expect(rig.answer(0x200e)?.status == 0x0c)
        #expect(rig.controller.counters.linksOpened == 0)
    }

    @Test func atFourLinksALeCreateConnectionIsAnsweredAndStaysPendingWithNothingCompleted() {
        let rig = rig()
        for number in 1...4 { #expect(rig.connect(BluetoothRig.peer(number)) == UInt16(number)) }
        rig.link.clearCalls()
        let fifth = BluetoothRig.peer(5)
        rig.link.knownPeers.insert(fifth)
        let events = rig.command(0x200d, BluetoothRig.createConnection(peer: fifth))
        #expect(events.count == 1)
        #expect(events[0].isStatus && events[0].status == 0)
        #expect(rig.layerCalls.isEmpty)
        #expect(rig.link.calls == [.setWanted([fifth])])
        rig.advance(milliseconds: 600_000)
        #expect(rig.events().isEmpty)
        #expect(rig.layerCalls.isEmpty)
        // It is the procedure that is pending: another create is refused, and a cancel ends it with the zero address.
        #expect(rig.answer(0x200d, BluetoothRig.createConnection(peer: fifth))?.status == 0x0c)
        let cancel = rig.command(0x200e)
        #expect(cancel.count == 2)
        #expect(cancel[0].isComplete && cancel[0].status == 0)
        #expect(cancel[1].subevent == 0x01 && cancel[1].parameters[1] == 0x02)
        #expect(Array(cancel[1].parameters[5..<12]) == [0, 0, 0, 0, 0, 0, 0])
        #expect(rig.link.calls.last == .setWanted([]))
        #expect(rig.answer(0x200e)?.status == 0x0c)
    }

    @Test func whenALinkEndsAPendingProcedureAsksTheRadioAndCompletesNamingTheCandidate() {
        for byGuest in [false, true] {
            let rig = rig()
            let handles = (1...4).map { rig.connect(BluetoothRig.peer($0))! }
            let candidates = (5...9).map { BluetoothRig.peer($0) }
            for peer in candidates {
                rig.link.knownPeers.insert(peer)
                rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            }
            rig.controller.linkAdvertisement(HciAdvertisingReport(address: candidates[2], connectable: true, data: []))
            rig.link.clearCalls()
            #expect(rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1)).count == 1)
            #expect(rig.layerCalls.isEmpty)
            // A link ends: the radio is asked for every candidate, the one heard last first, and only then.
            if byGuest {
                rig.command(0x0406, HciEvents.le16(handles[0]) + [0x13])
            } else {
                rig.controller.linkDisconnected(handle: handles[0], reason: 0x08)
            }
            let asked = rig.layerCalls.compactMap { call -> HciAddress? in
                if case .connect(let address, _) = call { return address }
                return nil
            }
            #expect(asked.first == candidates[2] && asked.count == 5, "guest \(byGuest)")
            let events = rig.events()
            #expect(!events.contains { $0.subevent == 0x01 }, "guest \(byGuest)")
            #expect(rig.connected(candidates[2]) == 5, "guest \(byGuest)")
            let completion = rig.events().first { $0.subevent == 0x01 }
            #expect(completion?.parameters[1] == 0)
            #expect(Array(completion?.parameters[6..<12] ?? []) == candidates[2].bytes)
        }
    }

    @Test func aGdLikeLoopAtTheLimitSendsOneCommandAndGetsNoCompletionForTenMinutes() {
        let rig = rig()
        let model = GdConnectModel(rig)
        for number in 1...4 { #expect(rig.connect(BluetoothRig.peer(number)) == UInt16(number)) }
        rig.link.clearCalls()
        for number in 5...9 { rig.link.knownPeers.insert(BluetoothRig.peer(number)) }
        model.add((5...9).map { BluetoothRig.peer($0) })
        // Ten simulated minutes, a second at a time.
        for _ in 0..<600 {
            rig.advance(milliseconds: 1000)
            model.react(to: rig.events())
        }
        #expect(model.createCommands == 1)
        #expect(model.completions.isEmpty)
        #expect(model.armed)
        #expect(rig.layerCalls.isEmpty)
        // A link ends: one radio connect follows for a candidate, and then a completion naming it.
        rig.controller.linkDisconnected(handle: 1, reason: 0x08)
        model.react(to: rig.events())
        let connects = rig.layerCalls.filter { if case .connect = $0 { true } else { false } }
        #expect(connects.count == 5)
        #expect(model.completions.isEmpty)
        let winner = BluetoothRig.peer(7)
        model.react(to: { rig.connected(winner); return rig.events() }())
        #expect(model.completions.count == 1 && model.completions[0].status == 0)
        #expect(model.completions[0].address == winner.bytes)
        // A cancel at the limit is the stack's ordinary path: Command Complete, then 0x02 with the zero address.
        for number in 1...4 where rig.controller.state.links.count < BluetoothLimits.links {
            rig.link.knownPeers.insert(BluetoothRig.peer(20 + number))
            rig.connect(BluetoothRig.peer(20 + number))
        }
        model.cancel()
        #expect(model.completions.last?.status == 0x02)
        #expect(model.completions.last?.address == [0, 0, 0, 0, 0, 0])
        #expect(model.createCommands <= 3)
    }

    @Test func aSuccessThatCouldOnlyBeAStaleAttemptAtTheLimitIsAnsweredNilAndNotReported() {
        let rig = rig()
        for number in 1...4 { rig.connect(BluetoothRig.peer(number)) }
        _ = rig.events()
        #expect(rig.controller.linkConnected(HciConnectAttempt(raw: 5000)) == nil)
        rig.controller.linkConnectFailed(HciConnectAttempt(raw: 5001))
        #expect(rig.events().isEmpty)
        #expect(rig.controller.state.links.count == BluetoothLimits.links)
    }

    @Test func aDirectConnectToAPeerThatIsLinkedIsRefusedWith0B() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        rig.connect(peer)
        #expect(rig.answer(0x200d, BluetoothRig.createConnection(peer: peer))?.status == 0x0b)
    }

    @Test func aPeerTheLayerDoesNotKnowIsAskedAgainWhenItIsHeard() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        #expect(rig.layerCalls == [.connect(peer, known: false)])
        rig.advance(milliseconds: 5000)
        #expect(rig.events().isEmpty)
        // Heard (also with no scan of the guest's): the layer knows it now, the guest hears nothing.
        rig.link.knownPeers.insert(peer)
        rig.controller.linkAdvertisement(HciAdvertisingReport(address: peer, connectable: true, data: [2, 1, 6]))
        #expect(rig.layerCalls == [.connect(peer, known: false), .connect(peer, known: true)])
        #expect(rig.events().isEmpty)
        #expect(rig.connected(peer) == 1)
    }

    /// The peers the layer was asked to connect, in order.
    private func asked(_ rig: BluetoothRig) -> [HciAddress] {
        rig.layerCalls.compactMap { call -> HciAddress? in
            if case .connect(let address, _) = call { return address }
            return nil
        }
    }

    @Test func twoPeersTheLayerDoesNotKnowAreEachAskedOnceBeforeAnySighting() {
        let rig = rig()
        let a = BluetoothRig.peer(1), b = BluetoothRig.peer(2)
        for peer in [a, b] { rig.command(0x2011, BluetoothRig.acceptEntry(peer)) }
        rig.link.clearCalls()
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
        #expect(rig.link.calls == [.setWanted([a, b]), .connect(a, known: false), .connect(b, known: false)])
        // Time passing asks nothing; a sighting asks that peer, once.
        rig.advance(milliseconds: 5000)
        #expect(asked(rig) == [a, b])
        rig.link.knownPeers.insert(b)
        rig.controller.linkAdvertisement(HciAdvertisingReport(address: b, connectable: true, data: []))
        #expect(asked(rig) == [a, b, b])
        #expect(rig.link.lastAttempt(for: b) != nil)
    }

    @Test func aPeerHeardAfterCreateIsAskedFirstWhenALinkFreesASlot() {
        let rig = rig()
        for number in 1...4 { #expect(rig.connect(BluetoothRig.peer(number)) == UInt16(number)) }
        let waiting = (5...13).map { BluetoothRig.peer($0) }
        for peer in waiting {
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            rig.link.knownPeers.insert(peer)
        }
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
        // At four links nothing is asked; the ninth is heard (and so is the sixth, earlier) while the procedure waits.
        for peer in [waiting[1], waiting[8]] {
            rig.controller.linkAdvertisement(HciAdvertisingReport(address: peer, connectable: true, data: []))
        }
        rig.link.clearCalls()
        rig.controller.linkDisconnected(handle: 1, reason: 0x08)
        // The eight asked are the most recently heard first, then the ones never heard in list order.
        let expected = [waiting[8], waiting[1]] + [waiting[0]] + waiting[2...6]
        #expect(asked(rig) == expected)
        #expect(!asked(rig).contains(waiting[7]))
    }

    @Test func aPeerThatWasLinkedWhenTheProcedureBeganIsAskedWhenItsLinkEnds() {
        for guestEnds in [false, true] {
            let rig = rig()
            let peer = BluetoothRig.peer(1)
            let handle = rig.connect(peer)!
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            rig.link.clearCalls()
            rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
            #expect(rig.link.calls == [.setWanted([peer])])
            if guestEnds {
                rig.command(0x0406, HciEvents.le16(handle) + [0x13])
                // The guest just disconnected it: a second's wait first.
                #expect(asked(rig).isEmpty)
                rig.advance(milliseconds: 999)
                #expect(asked(rig).isEmpty)
                rig.advance(milliseconds: 1)
            } else {
                rig.controller.linkDisconnected(handle: handle, reason: 0x08)
            }
            #expect(asked(rig) == [peer], "guest \(guestEnds)")
            #expect(rig.connected(peer) == 2, "guest \(guestEnds)")
        }
        // A peer the layer lost when the link ended is asked when it is next heard.
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        let handle = rig.connect(peer)!
        rig.command(0x2011, BluetoothRig.acceptEntry(peer))
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
        rig.link.knownPeers.remove(peer)
        rig.link.clearCalls()
        rig.controller.linkDisconnected(handle: handle, reason: 0x08)
        #expect(rig.layerCalls == [.connect(peer, known: false)])
        rig.link.knownPeers.insert(peer)
        rig.controller.linkAdvertisement(HciAdvertisingReport(address: peer, connectable: true, data: []))
        #expect(asked(rig) == [peer, peer])
        #expect(rig.connected(peer) == 2)
    }

    // MARK: The accept list

    @Test func aConnectThroughTheAcceptListAsksTheMostRecentlyHeardFirst() {
        let rig = rig()
        let peers = (1...3).map { BluetoothRig.peer($0) }
        for peer in peers {
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            rig.link.knownPeers.insert(peer)
        }
        for number in [2, 3, 1, 2] {
            rig.controller.linkAdvertisement(HciAdvertisingReport(address: peers[number - 1], connectable: true, data: []))
        }
        rig.link.clearCalls()
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(9), policy: 1))
        #expect(rig.layerCalls == [peers[1], peers[0], peers[2]].map { .connect($0, known: true) })
        // The first to connect wins; the others are cancelled; a second that races in is refused.
        rig.link.clearCalls()
        #expect(rig.connected(peers[0]) == 1)
        #expect(rig.layerCalls == [.cancelConnect(peers[1]), .cancelConnect(peers[2])])
        #expect(rig.connected(peers[1]) == nil)
        #expect(rig.events().count == 1)
    }

    @Test func atMostEightRadioConnectsArePendingAndAFailureAsksTheNext() {
        let rig = rig()
        let peers = (1...12).map { BluetoothRig.peer($0) }
        for peer in peers {
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            rig.link.knownPeers.insert(peer)
        }
        rig.link.clearCalls()
        rig.command(0x200d, BluetoothRig.createConnection(peer: peers[0], policy: 1))
        #expect(rig.layerCalls == peers.prefix(8).map { .connect($0, known: true) })
        rig.link.clearCalls()
        rig.connectFailed(peers[0])
        #expect(rig.layerCalls == [.connect(peers[8], known: true)])
        #expect(rig.events().isEmpty)
        #expect(BluetoothLimits.pendingConnects == 8)
    }

    @Test func nineKnownPeersHeardBeforeTheyWereAddedAreAskedTheEightMostRecentlyHeard() {
        let rig = rig()
        let peers = (1...9).map { BluetoothRig.peer($0) }
        for peer in peers { rig.link.knownPeers.insert(peer) }
        // Heard, in this order, before any of them is on the accept list: peer 5 longest ago, peer 6 last.
        let order = [5, 1, 9, 2, 8, 3, 7, 4, 6]
        for number in order {
            rig.controller.linkAdvertisement(HciAdvertisingReport(address: peers[number - 1], connectable: true, data: []))
        }
        for peer in peers { rig.command(0x2011, BluetoothRig.acceptEntry(peer)) }
        rig.link.clearCalls()
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
        let asked = rig.layerCalls.compactMap { call -> HciAddress? in
            if case .connect(let address, _) = call { return address }
            return nil
        }
        #expect(asked == order.reversed().prefix(8).map { peers[$0 - 1] })
        #expect(!asked.contains(peers[4]))
        // An address that is not on the accept list is remembered too, up to 256 of them, the least recently heard going.
        let other = rig
        for number in 100..<(100 + BluetoothLimits.heardAddresses + 5) {
            other.controller.linkAdvertisement(HciAdvertisingReport(address: BluetoothRig.peer(number), connectable: true, data: []))
        }
        #expect(other.controller.sightings.count == BluetoothLimits.heardAddresses)
        #expect(other.controller.sightings.rank(BluetoothRig.peer(100)) == nil)
        #expect(other.controller.sightings.rank(BluetoothRig.peer(100 + BluetoothLimits.heardAddresses + 4)) != nil)
    }

    @Test func aFailedCandidateIsAskedAgainAfterOneAndTwoSecondsAndItsThirdFailureEndsTheProcedure() {
        let rig = rig()
        let a = BluetoothRig.peer(1), b = BluetoothRig.peer(2)
        for peer in [a, b] {
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            rig.link.knownPeers.insert(peer)
        }
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
        let started = rig.now
        func connects(_ peer: HciAddress) -> Int { rig.layerCalls.filter { $0 == .connect(peer, known: true) }.count }
        #expect(connects(a) == 1 && connects(b) == 1)
        // A fails while B is open: nothing is reported, A is asked again one second after its failure.
        rig.connectFailed(a)
        #expect(rig.events().isEmpty)
        #expect(rig.controller.nextDeadline == started + 1000 * BluetoothLimits.nanosecondsPerMillisecond)
        rig.advance(milliseconds: 999)
        #expect(connects(a) == 1)
        rig.advance(milliseconds: 1)
        #expect(connects(a) == 2)
        // It fails again: two seconds later.
        rig.connectFailed(a)
        rig.advance(milliseconds: 1999)
        #expect(connects(a) == 2)
        rig.advance(milliseconds: 1)
        #expect(connects(a) == 3)
        #expect(rig.now == started + 3000 * BluetoothLimits.nanosecondsPerMillisecond)
        #expect(rig.events().isEmpty)
        // The third failure ends the procedure with 0x3E naming A, and B's attempt is cancelled.
        rig.link.clearCalls()
        rig.connectFailed(a)
        let events = rig.events()
        #expect(events.count == 1 && events[0].parameters[1] == 0x3e)
        #expect(Array(events[0].parameters[6..<12]) == a.bytes)
        #expect(rig.layerCalls == [.cancelConnect(b)])
        #expect(rig.link.calls.last == .setWanted([]))
        #expect(rig.controller.nextDeadline == nil)
    }

    @Test func aRetryThatIsDueTakesBackTheSlotThatPassedToAnotherCandidate() {
        let rig = rig()
        let peers = (1...9).map { BluetoothRig.peer($0) }
        for peer in peers {
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            rig.link.knownPeers.insert(peer)
        }
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
        #expect(asked(rig) == Array(peers.prefix(8)))
        let a = peers[0], ninth = peers[8]
        func activeCount() -> Int { rig.controller.state.pending?.candidates.filter { $0.state == .active }.count ?? 0 }
        // A fails and its slot passes to the ninth: eight attempts are pending, the other seven never end.
        rig.link.clearCalls()
        rig.connectFailed(a)
        #expect(rig.layerCalls == [.connect(ninth, known: true)])
        #expect(activeCount() == 8)
        let failedAt = rig.now
        #expect(rig.controller.nextDeadline == failedAt + 1000 * BluetoothLimits.nanosecondsPerMillisecond)
        rig.link.clearCalls()
        rig.advance(milliseconds: 999)
        #expect(rig.layerCalls.isEmpty)
        // At its second A is asked again: the slot that passed comes back, and the ninth waits for the next free one.
        rig.advance(milliseconds: 1)
        #expect(rig.layerCalls == [.cancelConnect(ninth), .connect(a, known: true)])
        #expect(activeCount() == 8)
        #expect(rig.controller.state.pending?.candidates.first { $0.address == ninth }?.state == .untried)
        #expect(rig.controller.state.pending?.candidates.first { $0.address == ninth }?.failures == 0)
        // A fails again: the slot passes again, and A's second retry takes it back two seconds later.
        rig.link.clearCalls()
        rig.connectFailed(a)
        #expect(rig.layerCalls == [.connect(ninth, known: true)])
        rig.link.clearCalls()
        rig.advance(milliseconds: 1999)
        #expect(rig.layerCalls.isEmpty)
        rig.advance(milliseconds: 1)
        #expect(rig.layerCalls == [.cancelConnect(ninth), .connect(a, known: true)])
        // The third failure ends the procedure naming A, and nothing waits for a timer.
        rig.link.clearCalls()
        rig.connectFailed(a)
        let events = rig.events()
        #expect(events.count == 1 && events[0].parameters[1] == 0x3e)
        #expect(Array(events[0].parameters[6..<12]) == a.bytes)
        #expect(rig.controller.nextDeadline == nil)
        #expect(rig.controller.state.pending == nil)
    }

    @Test func aRetryThatIsDueWaitsForAFreeSlotWhenEveryOtherAttemptIsARetryToo() {
        let rig = rig()
        let peers = (1...9).map { BluetoothRig.peer($0) }
        for peer in peers {
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            rig.link.knownPeers.insert(peer)
        }
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
        // Peers 1-8 each fail once, and each retry takes its slot back from the ninth, then from one that was a retry.
        for peer in peers.prefix(8) { rig.connectFailed(peer) }
        #expect(rig.link.calls.filter { if case .connect(peers[8], _) = $0 { return true } else { return false } }.count >= 1)
        rig.link.clearCalls()
        rig.advance(milliseconds: 1000)
        let active = rig.controller.state.pending?.candidates.filter { $0.state == .active } ?? []
        #expect(active.count == BluetoothLimits.pendingConnects)
        #expect(active.allSatisfy { $0.address != peers[8] })
        #expect(asked(rig).count == 8 && Set(asked(rig)).count == 8)
        // Nothing can be done while every attempt is a retry: the ninth is asked when one of them ends.
        rig.link.clearCalls()
        rig.connectFailed(peers[0])
        #expect(asked(rig) == [peers[8]])
    }

    /// Nine candidates: peers 1-8 fail at time zero and are asked again at one second; the ninth is asked in
    /// the slot of the first to fail and fails at a quarter second. At 1.25 s its retry is due, and all eight
    /// attempts are retries that already failed once: nothing can be taken from them.
    private func ninthRetryDueWithEveryAttemptARetry(_ rig: BluetoothRig, ninthKnownAtFirst: Bool) -> [HciAddress] {
        let peers = (1...9).map { BluetoothRig.peer($0) }
        for peer in peers {
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            if ninthKnownAtFirst || peer != peers[8] { rig.link.knownPeers.insert(peer) }
        }
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
        for peer in peers.prefix(8) { rig.connectFailed(peer) }
        rig.advance(milliseconds: 250)
        if ninthKnownAtFirst {
            rig.connectFailed(peers[8])
        } else {
            // The layer learns the ninth, and reports its connect from inside the call that asked for it.
            rig.link.knownPeers.insert(peers[8])
            rig.controller.assertsOnReentry = false
            rig.link.reenter = { [unowned rig] call in
                guard case .connect(peers[8], true) = call, let attempt = rig.link.lastAttempt(for: peers[8]) else { return }
                _ = rig.controller.linkConnected(attempt)
            }
            rig.controller.linkAdvertisement(HciAdvertisingReport(address: peers[8], connectable: true, data: []))
            rig.link.reenter = nil
        }
        rig.advance(milliseconds: 750)
        return peers
    }

    @Test(arguments: [true, false])
    func aRetryThatIsDueAndFindsNoSlotKeepsItsPlaceAndItsCountAndLeavesAWake(ninthKnownAtFirst: Bool) {
        let rig = rig()
        let peers = ninthRetryDueWithEveryAttemptARetry(rig, ninthKnownAtFirst: ninthKnownAtFirst)
        let ninth = peers[8]
        func candidate(_ peer: HciAddress) -> HciPendingConnection.Candidate? {
            rig.controller.state.pending?.candidates.first { $0.address == peer }
        }
        // At one second the eight retries took their slots; the ninth's wait ends at 1.25 s.
        #expect(rig.controller.state.pending?.candidates.filter { $0.state == .active }.count == 8)
        rig.link.clearCalls()
        rig.advance(milliseconds: 250)
        // It is queued behind them: nothing is cancelled, nothing is asked, its count is kept, and a wake is left.
        #expect(rig.layerCalls.isEmpty)
        #expect(candidate(ninth)?.state == .untried && candidate(ninth)?.failures == 1)
        let wake = rig.controller.nextDeadline
        #expect(wake != nil && wake! > rig.now && wake! - rig.now <= 1000 * BluetoothLimits.nanosecondsPerMillisecond)
        // The wake finds it still blocked and leaves another; the retries that wait ahead of it are not disturbed.
        rig.advance(milliseconds: 1000)
        #expect(rig.layerCalls.isEmpty)
        #expect(candidate(ninth)?.state == .untried && candidate(ninth)?.failures == 1 && rig.controller.nextDeadline != nil)
        // The first slot that frees is its: the third peer's attempt fails.
        rig.connectFailed(peers[2])
        #expect(asked(rig) == [ninth])
        #expect(candidate(ninth)?.state == .active && candidate(ninth)?.failures == 1)
        #expect(candidate(peers[2])?.failures == 2)
        // It fails twice more with the count kept (the second wait is two seconds): the third failure is the end.
        rig.link.clearCalls()
        rig.connectFailed(ninth)
        #expect(candidate(ninth)?.failures == 2)
        #expect(candidate(ninth)?.state == .waiting(rig.now + 2000 * BluetoothLimits.nanosecondsPerMillisecond))
        rig.advance(milliseconds: 2000)
        // The slot it left and the third peer's second wait end together: one of the two is asked, the other
        // (with its two failures) waits for the next slot, and a slot that frees goes to it.
        #expect([candidate(peers[2])?.state, candidate(ninth)?.state].filter { $0 == .active }.count == 1)
        #expect(candidate(ninth)?.failures == 2)
        if candidate(ninth)?.state == .untried {
            rig.connectFailed(peers[0])
            #expect(candidate(ninth)?.state == .active)
        }
        rig.connectFailed(ninth)
        let events = rig.events()
        #expect(events.count == 1 && events[0].subevent == 0x01 && events[0].parameters[1] == 0x3e)
        #expect(Array(events[0].parameters[6..<12]) == ninth.bytes)
        #expect(rig.controller.state.pending == nil && rig.controller.nextDeadline == nil)
    }

    @Test func aRetryIsANewAttemptAndTheFirstAttemptsLateResultIsInert() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(peer)
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        let first = rig.link.lastAttempt(for: peer)!
        rig.controller.linkConnectFailed(first)
        rig.advance(milliseconds: 1000)
        let second = rig.link.lastAttempt(for: peer)!
        #expect(second != first)
        rig.controller.linkConnectFailed(first)  // the layer repeats itself: ignored
        rig.advance(milliseconds: 5000)
        #expect(rig.layerCalls.filter { $0 == .connect(peer, known: true) }.count == 2)
        #expect(rig.controller.linkConnected(second) == 1)
    }

    @Test func aPeerTheGuestJustDisconnectedWaitsASecondBeforeItIsConnectedAgain() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        let handle = rig.connect(peer)!
        rig.command(0x0406, HciEvents.le16(handle) + [0x13])
        rig.link.clearCalls()
        rig.advance(milliseconds: 300)
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        #expect(rig.layerCalls.isEmpty)
        #expect(rig.controller.nextDeadline == rig.now + 700 * BluetoothLimits.nanosecondsPerMillisecond)
        rig.advance(milliseconds: 699)
        #expect(rig.layerCalls.isEmpty)
        rig.advance(milliseconds: 1)
        #expect(rig.layerCalls == [.connect(peer, known: true)])
        #expect(rig.controller.nextDeadline == nil)
        // Another peer, and the same one after the second, are not held.
        let other = BluetoothRig.peer(2)
        rig.link.knownPeers.insert(other)
        rig.command(0x200e)
        rig.link.clearCalls()
        rig.command(0x200d, BluetoothRig.createConnection(peer: other))
        #expect(rig.layerCalls == [.connect(other, known: true)])
    }

    @Test func theHoldOffTableIsBounded() {
        let rig = rig()
        for number in 1...40 {
            let peer = BluetoothRig.peer(number)
            rig.advance(milliseconds: 1)
            if let handle = rig.connect(peer) { rig.command(0x0406, HciEvents.le16(handle) + [0x13]) }
        }
        #expect(rig.controller.heldOff.count <= BluetoothLimits.disconnectedPeers)
        #expect(rig.controller.memoryUse < BluetoothLimits.memoryCeiling)
    }

    @Test func aPeerEvictedFromTheFullHoldOffTableStillWaitsOutItsSecond() {
        let rig = rig()
        let second = BluetoothLimits.nanosecondsPerMillisecond * 1000
        var firstDisconnect: UInt64 = 0
        // One more disconnect than the table holds, a millisecond apart: peer 1's entry goes for room.
        for number in 1...(BluetoothLimits.disconnectedPeers + 1) {
            rig.advance(milliseconds: 1)
            rig.controller.holdOff(BluetoothRig.peer(number))
            if number == 1 { firstDisconnect = rig.now }
        }
        #expect(rig.controller.heldOff.count == BluetoothLimits.disconnectedPeers)
        let first = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(first)
        rig.link.clearCalls()
        rig.command(0x200d, BluetoothRig.createConnection(peer: first))
        #expect(rig.layerCalls.isEmpty)
        #expect(rig.controller.nextDeadline == firstDisconnect + second)
        rig.now = firstDisconnect + second - BluetoothLimits.nanosecondsPerMillisecond
        rig.controller.tick()
        #expect(rig.layerCalls.isEmpty)
        rig.advance(milliseconds: 1)
        #expect(rig.layerCalls == [.connect(first, known: true)])
    }

    @Test func aPeerWithNoEntryWaitsForTheEvictedSecondAndOnlyForIt() {
        let rig = rig()
        for number in 1...(BluetoothLimits.disconnectedPeers + 1) {
            rig.advance(milliseconds: 1)
            rig.controller.holdOff(BluetoothRig.peer(number))
        }
        let stranger = BluetoothRig.peer(100)
        rig.link.knownPeers.insert(stranger)
        rig.link.clearCalls()
        rig.command(0x200d, BluetoothRig.createConnection(peer: stranger))
        #expect(rig.layerCalls.isEmpty)
        rig.advance(milliseconds: 1000)
        #expect(rig.layerCalls == [.connect(stranger, known: true)])
        rig.command(0x200e)
        rig.link.clearCalls()
        rig.command(0x200d, BluetoothRig.createConnection(peer: stranger))
        #expect(rig.layerCalls == [.connect(stranger, known: true)])
    }

    @Test func aTableThatNeverFillsHoldsOnlyTheDisconnectedPeers() {
        let rig = rig()
        for number in 1...BluetoothLimits.disconnectedPeers {
            rig.advance(milliseconds: 1)
            rig.controller.holdOff(BluetoothRig.peer(number))
        }
        let stranger = BluetoothRig.peer(100)
        rig.link.knownPeers.insert(stranger)
        rig.link.clearCalls()
        rig.command(0x200d, BluetoothRig.createConnection(peer: stranger))
        #expect(rig.layerCalls == [.connect(stranger, known: true)])
    }

    // MARK: Links

    @Test func theGuestDisconnectsALinkAndNoLateEventFollows() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        let handle = rig.connect(peer)!
        rig.link.clearCalls()
        let events = rig.command(0x0406, HciEvents.le16(handle) + [0x13])
        #expect(events.count == 2)
        #expect(events[0].isStatus && events[0].status == 0)
        #expect(events[1] == BluetoothEvent(code: 0x05, parameters: [0, 1, 0, 0x16]))
        #expect(rig.layerCalls == [.disconnect(1)])
        rig.controller.linkDisconnected(handle: 1, reason: 0x08)
        #expect(rig.events().isEmpty)
        #expect(rig.answer(0x0406, HciEvents.le16(handle) + [0x13])?.status == 0x02)
        #expect(rig.controller.counters.linksEndedByGuest == 1)
        #expect(rig.controller.counters.linksEndedByRadio == 0)
    }

    @Test func aRadioDisconnectionIsReportedWithItsReason() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.controller.linkDisconnected(handle: handle, reason: 0x08)
        #expect(rig.events() == [BluetoothEvent(code: 0x05, parameters: [0, 1, 0, 0x08])])
        rig.controller.linkDisconnected(handle: handle, reason: 0x08)
        rig.controller.linkDisconnected(handle: 77, reason: 0x08)
        #expect(rig.events().isEmpty)
        #expect(rig.controller.counters.linksEndedByRadio == 1)
    }

    @Test func handlesCountUpSkipTheOnesInUseAndWrapAt0EFF() {
        let rig = rig()
        let first = rig.connect(BluetoothRig.peer(1))!
        #expect(first == 1)
        rig.command(0x0406, HciEvents.le16(first) + [0x13])
        #expect(rig.connect(BluetoothRig.peer(2)) == 2)  // not 1 again
        rig.controller.nextHandle = 2
        #expect(rig.connect(BluetoothRig.peer(3)) == 3)  // 2 is in use: skipped
        rig.controller.nextHandle = 1
        rig.command(0x0406, HciEvents.le16(3) + [0x13])
        #expect(rig.connect(BluetoothRig.peer(5)) == 1)  // free again, and used once the counter comes back
        rig.controller.nextHandle = BluetoothLimits.largestHandle
        #expect(rig.connect(BluetoothRig.peer(4)) == BluetoothLimits.largestHandle)
        #expect(rig.controller.nextHandle == 1)
        #expect(BluetoothLimits.largestHandle == 0x0eff)
    }

    @Test func aConnectionUpdateIsAcknowledgedAsAskedAndRangesAreChecked() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        func update(minimum: UInt16 = 0x10, maximum: UInt16 = 0x20, latency: UInt16 = 2, timeout: UInt16 = 0x100, handle: UInt16 = 1) -> [UInt8] {
            HciEvents.le16(handle) + HciEvents.le16(minimum) + HciEvents.le16(maximum) + HciEvents.le16(latency)
                + HciEvents.le16(timeout) + HciEvents.le16(0) + HciEvents.le16(0)
        }
        let events = rig.command(0x2013, update())
        #expect(events.count == 2)
        #expect(events[0].isStatus && events[0].status == 0)
        #expect(events[1].parameters == [0x03, 0, 1, 0, 0x20, 0, 2, 0, 0x00, 0x01])
        #expect(rig.answer(0x2013, update(minimum: 5))?.status == 0x12)
        #expect(rig.answer(0x2013, update(minimum: 0x30))?.status == 0x12)
        #expect(rig.answer(0x2013, update(latency: 0x1f4))?.status == 0x12)
        #expect(rig.answer(0x2013, update(timeout: 9))?.status == 0x12)
        #expect(rig.answer(0x2013, update(handle: handle + 1))?.status == 0x02)
    }

    @Test func remoteFeaturesAndVersionAreTheControllersOwn() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        let features = rig.command(0x2016, HciEvents.le16(handle))
        #expect(features[0].isStatus && features[0].status == 0)
        #expect(features[1].parameters == [0x04, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0])
        let version = rig.command(0x041d, HciEvents.le16(handle))
        #expect(version[0].isStatus && version[0].status == 0)
        #expect(version[1] == BluetoothEvent(code: 0x0c, parameters: [0, 1, 0, 9, 0xff, 0xff, 0, 0]))
        #expect(rig.answer(0x2016, HciEvents.le16(9))?.status == 0x02)
        #expect(rig.answer(0x041d, HciEvents.le16(9))?.status == 0x02)
    }

    @Test func startingEncryptionIsRefusedBecauseNoKeyExists() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        let answer = rig.answer(0x2019, HciEvents.le16(handle) + [UInt8](repeating: 0, count: 26))
        #expect(answer?.isStatus == true && answer?.status == 0x0c)
        #expect(rig.events().isEmpty)
    }

    @Test func theSignalStrengthIsTheLastOneAndTheRadioIsAskedOnceASecond() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.link.clearCalls()
        #expect(rig.command(0x1405, HciEvents.le16(handle))[0].returned == [0, 1, 0, 127])
        #expect(rig.layerCalls == [.readRSSI(1)])
        rig.controller.linkRSSI(handle: handle, rssi: -60)
        rig.advance(milliseconds: 999)
        #expect(rig.command(0x1405, HciEvents.le16(handle))[0].returned == [0, 1, 0, UInt8(bitPattern: -60)])
        #expect(rig.layerCalls == [.readRSSI(1)])
        rig.advance(milliseconds: 1)
        rig.command(0x1405, HciEvents.le16(handle))
        #expect(rig.layerCalls == [.readRSSI(1), .readRSSI(1)])
    }

    // MARK: ACL data and credits

    @Test func eachPacketUsesACreditAndTheReturnsComeInOneEventPerHandleWithinTenMilliseconds() {
        let rig = rig()
        let first = rig.connect(BluetoothRig.peer(1))!, second = rig.connect(BluetoothRig.peer(2))!
        rig.link.clearCalls()
        for _ in 0..<3 { rig.send(.acl(handleAndFlags: first, data: [1, 2, 3])) }
        rig.send(.acl(handleAndFlags: second | 0x1000, data: [9]))
        rig.send(.acl(handleAndFlags: first, data: [4]))
        #expect(rig.layerCalls.count == 5)
        #expect(rig.layerCalls[0] == .acl(handle: 1, boundary: 0, data: [1, 2, 3]))
        #expect(rig.layerCalls[3] == .acl(handle: 2, boundary: 1, data: [9]))
        #expect(rig.events().isEmpty)
        #expect(rig.controller.nextDeadline == rig.now + 10 * BluetoothLimits.nanosecondsPerMillisecond)
        rig.advance(milliseconds: 9)
        #expect(rig.events().isEmpty)
        rig.advance(milliseconds: 1)
        let events = rig.events()
        #expect(events == [BluetoothEvent(code: 0x13, parameters: [2, 1, 0, 4, 0, 2, 0, 1, 0])])
        #expect(rig.controller.nextDeadline == nil)
    }

    @Test func theCompletedPacketsEventIsNotMaskableSoNoCreditIsFreedWithoutIt() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.command(0x0c01, [UInt8](repeating: 0, count: 8))
        for _ in 0..<BluetoothLimits.leCredits { rig.send(.acl(handleAndFlags: handle, data: [1])) }
        #expect(rig.events().isEmpty)
        rig.advance(milliseconds: 10)
        // The guest's mask is clear, and the event still reaches it: the credits are returned only with it.
        #expect(rig.events() == [BluetoothEvent(code: 0x13, parameters: [1, 1, 0, UInt8(BluetoothLimits.leCredits), 0])])
        rig.link.clearCalls()
        rig.send(.acl(handleAndFlags: handle, data: [2]))
        #expect(rig.layerCalls == [.acl(handle: 1, boundary: 0, data: [2])])
        #expect(rig.controller.counters.aclOverCredit == 0)
    }

    @Test func aPacketTheRadioHoldsKeepsItsCreditUntilTheLayerReleasesIt() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.link.aclDisposition = .held
        for _ in 0..<BluetoothLimits.leCredits { rig.send(.acl(handleAndFlags: handle, data: [1])) }
        rig.advance(milliseconds: 100)
        #expect(rig.events().isEmpty)
        // The sixteen are out: the guest sends no more; if it does, the packet is dropped and counted.
        rig.link.clearCalls()
        rig.send(.acl(handleAndFlags: handle, data: [1]))
        #expect(rig.layerCalls.isEmpty)
        #expect(rig.controller.counters.aclOverCredit == 1)
        rig.controller.linkReleaseCredit(handle: handle)
        rig.controller.linkReleaseCredit(handle: handle)
        rig.advance(milliseconds: 10)
        #expect(rig.events() == [BluetoothEvent(code: 0x13, parameters: [1, 1, 0, 2, 0])])
        rig.link.aclDisposition = .consumed
        rig.send(.acl(handleAndFlags: handle, data: [1]))
        #expect(rig.layerCalls.count == 1)
    }

    @Test func aReleaseTheLayerHasNoPacketForIsIgnored() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.controller.linkReleaseCredit(handle: handle)
        rig.controller.linkReleaseCredit(handle: 99)
        rig.advance(milliseconds: 100)
        #expect(rig.events().isEmpty)
        #expect(rig.controller.nextDeadline == nil)
    }

    @Test func packetsForNoLinkOrWithBroadcastFlagsAreDroppedAndCounted() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.link.clearCalls()
        rig.send(.acl(handleAndFlags: 5, data: [1]))
        rig.send(.acl(handleAndFlags: handle | 0x4000, data: [1]))
        rig.send(.acl(handleAndFlags: handle | 0x8000, data: [1]))
        rig.send(.acl(handleAndFlags: handle | 0x3000, data: [1]))
        #expect(rig.layerCalls.isEmpty)
        #expect(rig.controller.counters.aclUnknownHandle == 1)
        #expect(rig.controller.counters.aclBadFlags == 3)
        #expect(rig.controller.violation == nil)
        rig.advance(milliseconds: 100)
        #expect(rig.events().isEmpty)
    }

    @Test func sixtyFiveBadPacketsInSixtySecondsCloseTheStreamAndSixtyFourAMinuteNever() {
        // 65 in one burst.
        let burst = rig()
        for _ in 0..<BluetoothLimits.packetViolationsBeforeClose { burst.send(.acl(handleAndFlags: 9, data: [])) }
        #expect(burst.controller.violation == nil)
        burst.send(.acl(handleAndFlags: 9, data: []))
        #expect(burst.controller.violation == .packetFlood)
        #expect(burst.controller.counters.aclUnknownHandle == 65)
        // 64 a minute for ten minutes: a window of 60 seconds never holds 65.
        let slow = rig()
        for _ in 0..<10 {
            for _ in 0..<BluetoothLimits.packetViolationsBeforeClose { slow.send(.acl(handleAndFlags: 9, data: [])) }
            slow.advance(milliseconds: 60_000)
        }
        #expect(slow.controller.violation == nil)
        #expect(slow.controller.counters.aclUnknownHandle == 640)
        // 65 spread over a little under a minute are enough.
        let spread = rig()
        for _ in 0...BluetoothLimits.packetViolationsBeforeClose {
            spread.send(.acl(handleAndFlags: 9, data: []))
            spread.advance(milliseconds: 900)
        }
        #expect(spread.controller.violation == .packetFlood)
        // The window belongs to the stream: the next stream starts with none.
        burst.reopen()
        burst.send(.acl(handleAndFlags: 9, data: []))
        #expect(burst.controller.violation == nil)
        // Broadcast flags and over-credit packets are in the same window.
        let mixed = rig()
        let handle = mixed.connect(BluetoothRig.peer(1))!
        mixed.link.aclDisposition = .held
        for _ in 0..<BluetoothLimits.leCredits { mixed.send(.acl(handleAndFlags: handle, data: [1])) }
        for _ in 0..<30 { mixed.send(.acl(handleAndFlags: handle | 0x4000, data: [1])) }
        for _ in 0..<34 { mixed.send(.acl(handleAndFlags: handle, data: [1])) }
        #expect(mixed.controller.violation == nil)
        mixed.send(.acl(handleAndFlags: 77, data: [1]))
        #expect(mixed.controller.violation == .packetFlood)
    }

    @Test func aPacketForAHandleThatEndedWithinTwoSecondsIsAnUncountedUnchargedRace() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.link.aclDisposition = .held
        rig.send(.acl(handleAndFlags: handle, data: [1]))
        rig.link.clearCalls()
        rig.controller.linkDisconnected(handle: handle, reason: 0x08)
        _ = rig.events()
        #expect(rig.controller.state.creditsInUse == 0)
        for _ in 0..<200 { rig.send(.acl(handleAndFlags: handle, data: [2])) }
        #expect(rig.controller.violation == nil)
        #expect(rig.controller.counters.aclUnknownHandle == 0)
        #expect(rig.controller.state.creditsInUse == 0)
        #expect(rig.layerCalls.isEmpty)
        // Two seconds later it is an ordinary unknown handle.
        rig.advance(milliseconds: 2000)
        rig.send(.acl(handleAndFlags: handle, data: [2]))
        #expect(rig.controller.counters.aclUnknownHandle == 1)
        // The guest's own disconnect leaves the same grace, and only the last 16 ended handles are kept.
        let again = rig.connect(BluetoothRig.peer(2))!
        rig.command(0x0406, HciEvents.le16(again) + [0x13])
        rig.send(.acl(handleAndFlags: again, data: [2]))
        #expect(rig.controller.counters.aclUnknownHandle == 1)
        #expect(rig.controller.recentlyEnded.count <= BluetoothLimits.recentlyEndedHandles)
        // A command on such a handle is answered 0x02, and a late cancel 0x0C.
        #expect(rig.answer(0x0406, HciEvents.le16(again) + [0x13])?.status == 0x02)
        #expect(rig.command(0x1405, HciEvents.le16(again))[0].returned == [0x02, again.lowByte, again.highByte, 0])
        #expect(rig.answer(0x200e)?.status == 0x0c)
    }

    @Test func theLinksAnHciResetEndedLeaveTheSameTwoSecondGraceAsAnyEndedHandle() {
        // A link is up and the stack resets the controller; its packet for the handle was already on the stream.
        let rig = rig()
        let handles = [BluetoothRig.peer(1), BluetoothRig.peer(2)].map { rig.connect($0)! }
        rig.command(0x0c03)
        rig.setMasks()
        for handle in handles { rig.send(.acl(handleAndFlags: handle, data: [1])) }
        #expect(rig.controller.violation == nil)
        #expect(rig.controller.counters.aclUnknownHandle == 0)
        #expect(rig.controller.state.creditsInUse == 0)
        // It is a race, not a charge: with 64 counted drops in the window one more would close the stream.
        for _ in 0..<BluetoothLimits.packetViolationsBeforeClose { rig.send(.acl(handleAndFlags: 0x0eee, data: [1])) }
        #expect(rig.controller.counters.aclUnknownHandle == 64 && rig.controller.violation == nil)
        for handle in handles { rig.send(.acl(handleAndFlags: handle, data: [1])) }
        #expect(rig.controller.counters.aclUnknownHandle == 64 && rig.controller.violation == nil)
        // Two seconds later it is an ordinary unknown handle again.
        rig.advance(milliseconds: 2000)
        rig.send(.acl(handleAndFlags: handles[0], data: [1]))
        #expect(rig.controller.counters.aclUnknownHandle == 65)
        #expect(rig.controller.violation == .packetFlood)
        // A close of the stream and an open of the next leave no grace behind.
        let other = BluetoothRig()
        let linked = other.connect(BluetoothRig.peer(1))!
        other.reopen()
        other.setMasks()
        other.send(.acl(handleAndFlags: linked, data: [1]))
        #expect(other.controller.counters.aclUnknownHandle == 1)
    }

    @Test func theRadioEndingLinksWithGuestPacketsInFlightTenThousandTimesCountsAndClosesNothing() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        for _ in 0..<10_000 {
            let handle = rig.connect(peer)!
            rig.send(.acl(handleAndFlags: handle, data: [1]))
            rig.controller.linkDisconnected(handle: handle, reason: 0x08)
            rig.send(.acl(handleAndFlags: handle, data: [2]))  // in flight when the link ended
            rig.advance(milliseconds: 10)
            _ = rig.events()
        }
        #expect(rig.controller.violation == nil)
        #expect(rig.controller.counters.aclUnknownHandle == 0)
        #expect(rig.controller.counters.totalViolationCloses == 0)
        #expect(rig.controller.counters.linksEndedByRadio == 10_000)
    }

    @Test func aDisconnectionFreesTheCreditsOfItsHandleWithoutAnEvent() {
        let rig = rig()
        let first = rig.connect(BluetoothRig.peer(1))!
        rig.link.aclDisposition = .held
        for _ in 0..<10 { rig.send(.acl(handleAndFlags: first, data: [1])) }
        rig.command(0x0406, HciEvents.le16(first) + [0x13])
        let second = rig.connect(BluetoothRig.peer(2))!
        rig.link.clearCalls()
        for _ in 0..<BluetoothLimits.leCredits { rig.send(.acl(handleAndFlags: second, data: [1])) }
        #expect(rig.layerCalls.count == BluetoothLimits.leCredits)
        rig.advance(milliseconds: 50)
        #expect(rig.events().isEmpty)
        #expect(rig.controller.counters.aclOverCredit == 0)
    }

    @Test func aRadioDisconnectionFreesCreditsToo() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.link.aclDisposition = .held
        for _ in 0..<16 { rig.send(.acl(handleAndFlags: handle, data: [1])) }
        rig.controller.linkDisconnected(handle: handle, reason: 0x08)
        _ = rig.events()
        let next = rig.connect(BluetoothRig.peer(2))!
        for _ in 0..<16 { rig.send(.acl(handleAndFlags: next, data: [1])) }
        #expect(rig.controller.counters.aclOverCredit == 0)
    }

    @Test func aguestAclPacketOver251BytesClosesTheStream() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.send(.acl(handleAndFlags: handle, data: [UInt8](repeating: 1, count: 251)))
        #expect(rig.controller.violation == nil)
        rig.controller.receive([0x02, 1, 0, 252, 0])
        #expect(rig.controller.violation == .oversizedACL)
    }

    @Test func dataForTheGuestIsFragmentedAt251BytesWithTheStartAndContinuingFlags() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        let pdu = (0..<600).map { UInt8($0 & 0xff) }
        rig.controller.linkACL(handle: handle, pdu: pdu)
        _ = rig.events()
        #expect(rig.acl.map(\.handleAndFlags) == [0x2001, 0x1001, 0x1001])
        #expect(rig.acl.map(\.data.count) == [251, 251, 98])
        #expect(rig.acl.flatMap(\.data) == pdu)
        let before = rig.acl.count
        rig.controller.linkACL(handle: handle, pdu: [UInt8](repeating: 1, count: 251))
        rig.controller.linkACL(handle: handle, pdu: [UInt8](repeating: 1, count: 252))
        rig.controller.linkACL(handle: handle, pdu: [])
        rig.controller.linkACL(handle: 77, pdu: [1, 2, 3])
        _ = rig.events()
        #expect(rig.acl.count - before == 3)
        #expect(rig.acl.suffix(2).map(\.data.count) == [251, 1])
    }

    @Test func aPduIsTakenOnlyIfItFitsWholeUnder128KiBAndTheLayerIsToldWhenThereIsRoom() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        let pdu = [UInt8](repeating: 7, count: 500)
        // A 500-byte PDU is two ACL frames, 510 bytes on the stream: 257 of them make 131,070.
        var taken = 0
        while rig.controller.linkACL(handle: handle, pdu: pdu), taken < 10_000 { taken += 1 }
        #expect(rig.controller.violation == nil)
        #expect(taken == 257)
        #expect(rig.controller.outputByteCount == 131_070)
        #expect(rig.controller.outputByteCount <= BluetoothLimits.outboundForLayer)
        #expect(rig.controller.counters.aclRefused == 1)
        // Refused again, and not counted as a violation; nothing is lost that was taken.
        #expect(rig.controller.linkACL(handle: handle, pdu: pdu) == false)
        // The layer is told once, when the output has fallen to 64 KiB.
        rig.link.clearCalls()
        rig.controller.consumeOutput(rig.controller.outputByteCount - BluetoothLimits.outboundRoom - 1)
        #expect(rig.layerCalls.isEmpty)
        rig.controller.consumeOutput(1)
        #expect(rig.layerCalls == [.outputRoom])
        rig.controller.consumeOutput(1000)
        #expect(rig.layerCalls == [.outputRoom])
        #expect(rig.controller.linkACL(handle: handle, pdu: pdu))
    }

    @Test func theLastBytesUnder128KiBAreTakenByAPduThatFitsExactlyAndNotByOneThatDoesNot() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        // 256 PDUs of 500 bytes, and a 496-byte PDU of 506: 131,066 bytes.
        for _ in 0..<256 { #expect(rig.controller.linkACL(handle: handle, pdu: [UInt8](repeating: 7, count: 500))) }
        #expect(rig.controller.linkACL(handle: handle, pdu: [UInt8](repeating: 7, count: 496)))
        #expect(rig.controller.outputByteCount == BluetoothLimits.outboundForLayer - 6)
        // A byte of PDU is 6 on the stream: it fills the 128 KiB to the byte; the next does not fit.
        #expect(rig.controller.linkACL(handle: handle, pdu: [1]))
        #expect(rig.controller.outputByteCount == BluetoothLimits.outboundForLayer)
        #expect(rig.controller.counters.aclRefused == 0)
        #expect(rig.controller.linkACL(handle: handle, pdu: [1]) == false)
        #expect(rig.controller.outputByteCount == BluetoothLimits.outboundForLayer)
        #expect(rig.controller.counters.aclRefused == 1)
        // A PDU of several frames that is one byte too large is refused whole: not one of its frames is queued.
        rig.controller.consumeOutput(5)
        let before = rig.controller.outputByteCount
        #expect(rig.controller.linkACL(handle: handle, pdu: [UInt8](repeating: 3, count: 252)) == false)
        #expect(rig.controller.outputByteCount == before)
    }

    @Test func theRoomLeftAbove128KiBIsEnoughForEveryMandatoryEventThenAGuestThatReadsNothingIsClosed() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        while rig.controller.linkACL(handle: handle, pdu: [UInt8](repeating: 7, count: 500)) {}
        let above = rig.controller.outputByteCount
        // The layer's data never takes the 128 KiB that mandatory events keep.
        #expect(above <= BluetoothLimits.outboundForLayer)
        var sent = 0
        while rig.controller.violation == nil, sent < 20_000 {
            rig.send(.command(opcode: 0x1002, parameters: []))
            sent += 1
            #expect(rig.controller.outputByteCount <= BluetoothLimits.outbound)
        }
        #expect(rig.controller.violation == .outboundOverflow)
        #expect(sent > (BluetoothLimits.outbound - above) / 80)
        #expect(sent >= BluetoothLimits.outboundForLayer / 80)
    }

    @Test func aPduOfferedFromInsideALayerCallIsNotTakenAndTheLayerIsToldOnceTheDrainEnds() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let handle = rig.connect(BluetoothRig.peer(1))!
        // The bridge's notifications fill the output above 128 KiB; the guest has read nothing.
        let notification = [UInt8](repeating: 7, count: 500)
        while rig.controller.linkACL(handle: handle, pdu: notification) {}
        #expect(rig.controller.outputByteCount > BluetoothLimits.outboundForLayer - 520)
        let response = [UInt8](repeating: 9, count: 20)
        var answer: Bool?
        rig.link.reenter = { [unowned rig] call in
            guard case .acl = call else { return }
            answer = rig.controller.linkACL(handle: handle, pdu: response)
        }
        rig.link.clearCalls()
        // The guest's ATT request: the bridge answers it from inside the call it was handed to.
        rig.send(.acl(handleAndFlags: handle, data: [0x0a, 1, 0]))
        #expect(answer == false)
        let refused = rig.controller.counters.aclRefused
        // Nothing was kept; the layer is told once, when the entry point's drain ended, and offers it again.
        let rooms = { rig.link.calls.filter { $0 == .outputRoom }.count }
        #expect(rooms() == 1)
        #expect(rig.link.calls.last == .outputRoom)
        rig.link.reenter = nil
        _ = rig.frames()
        let afterRead = rig.link.calls.filter { $0 == .outputRoom }.count
        #expect(afterRead == 2)  // the size refusal of the fill, told at 64 KiB
        #expect(rig.controller.linkACL(handle: handle, pdu: response))
        _ = rig.events()
        #expect(rig.acl.last?.data == response)
        #expect(rig.controller.counters.aclRefused == refused)
        #expect(rig.controller.violation == nil)
    }

    @Test func anOfferThatIsRefusedAndKeptNothingOfDoesNotCountTowardTheSixtyFourDeferredCalls() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let handle = rig.connect(BluetoothRig.peer(1))!
        var answers: [Bool] = []
        // One layer call: 63 updates are kept for the drain, and two offers are refused and kept nothing of.
        rig.link.reenter = { [unowned rig] call in
            guard case .acl = call else { return }
            for _ in 0..<(BluetoothLimits.deferredLayerCalls - 1) { rig.controller.linkRSSI(handle: handle, rssi: -7) }
            for _ in 0..<2 { answers.append(rig.controller.linkACL(handle: handle, pdu: [1, 2, 3])) }
        }
        rig.link.clearCalls()
        rig.send(.acl(handleAndFlags: handle, data: [1]))
        #expect(answers == [false, false])
        #expect(rig.controller.violation == nil && rig.closes.isEmpty)
        #expect(rig.controller.counters.layerReentries == BluetoothLimits.deferredLayerCalls + 1)
        #expect(rig.controller.state.links[handle]?.rssi == -7)
        // The two offers are one notification, at the end of the drain.
        let notifications = rig.link.calls.filter { $0 == .outputRoom }.count
        #expect(notifications == 1)
        // The 65th call that is kept is the fault, with offers or without.
        rig.link.reenter = { [unowned rig] call in
            guard case .acl = call else { return }
            _ = rig.controller.linkACL(handle: handle, pdu: [1])
            for _ in 0...BluetoothLimits.deferredLayerCalls { rig.controller.linkRSSI(handle: handle, rssi: -8) }
        }
        rig.send(.acl(handleAndFlags: handle, data: [1]))
        #expect(rig.controller.violation == .seamFault && rig.closes == [.seamFault])
    }

    @Test func aLayerThatOffersFromInsideOutputRoomIsToldOncePerEntryPointAndOnlyByTheNextOne() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let handle = rig.connect(BluetoothRig.peer(1))!
        // The bridge answers each notification, and each answer, with an offer from inside the call.
        var offers = 0
        rig.link.reenter = { [unowned rig] call in
            switch call {
            case .readRSSI, .outputRoom:
                offers += 1
                _ = rig.controller.linkACL(handle: handle, pdu: [2])
            default: break
            }
        }
        func rooms() -> Int { rig.link.calls.filter { $0 == .outputRoom }.count }
        rig.link.clearCalls()
        // The first entry point is told once, though the offer from inside its notification wants another.
        rig.send(.command(opcode: 0x1405, parameters: HciEvents.le16(handle)))
        #expect(rooms() == 1 && rig.controller.violation == nil)
        // That offer is owed to the next entry point, which tells the layer once, and so on: one at a time.
        for count in 2...6 {
            rig.advance(milliseconds: 1)
            #expect(rooms() == count)
        }
        #expect(offers == 7 && rig.controller.violation == nil && rig.closes.isEmpty)
        // Nothing of the controller's own asks for them: it has no wake for the notification.
        #expect(rig.controller.nextDeadline == nil)
    }

    @Test func anOfferFromInsideTheNotificationOfTheGuestsReadingWaitsForTheNextEntryPoint() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let handle = rig.connect(BluetoothRig.peer(1))!
        // The output is above 128 KiB, so an offer is refused by size and the layer is owed the notification.
        while rig.controller.linkACL(handle: handle, pdu: [UInt8](repeating: 7, count: 500)) {}
        var offers = 0
        rig.link.reenter = { [unowned rig] call in
            if case .outputRoom = call {
                offers += 1
                _ = rig.controller.linkACL(handle: handle, pdu: [3])
            }
        }
        func rooms() -> Int { rig.link.calls.filter { $0 == .outputRoom }.count }
        rig.link.clearCalls()
        // The guest reads down to 64 KiB: its entry point tells the layer once, and the offer made from inside
        // that notification is the next entry point's.
        rig.controller.consumeOutput(rig.controller.outputByteCount - BluetoothLimits.outboundRoom)
        #expect(rooms() == 1 && offers == 1)
        rig.controller.consumeOutput(1)
        #expect(rooms() == 2 && offers == 2)
        #expect(rig.controller.violation == nil)
    }

    // MARK: Advertising reports

    private func report(_ peer: HciAddress, connectable: Bool = true, data: [UInt8] = [2, 1, 6], response: [UInt8]? = nil, rssi: Int8 = -50)
        -> HciAdvertisingReport
    {
        HciAdvertisingReport(address: peer, connectable: connectable, data: data, scanResponse: response, rssi: rssi)
    }

    private func scanning(_ rig: BluetoothRig, active: Bool = false, duplicates: Bool = false, policy: UInt8 = 0) {
        rig.command(0x200b, [active ? 1 : 0, 0x10, 0, 0x10, 0, 0, policy])
        rig.command(0x200c, [1, duplicates ? 1 : 0])
    }

    @Test func aReportIsAnLEAdvertisingReportWithTheTypeAddressDataAndSignal() throws {
        let rig = rig()
        scanning(rig)
        let peer = HciAddress(type: 1, bytes: sourceAddress)
        rig.controller.linkAdvertisement(report(peer))
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(2), connectable: false, data: [1, 2], rssi: 127))
        let events = rig.events()
        #expect(events.count == 2)
        #expect(events[0].parameters == [0x02, 1, 0x00, 1] + sourceAddress + [3, 2, 1, 6, 0xce])
        #expect(events[1].parameters == [0x02, 1, 0x03, 1] + BluetoothRig.peer(2).bytes + [2, 1, 2, 127])
        let golden = try BluetoothFixture.bytes("host-event-le-advertising-report")
        #expect(golden == BluetoothWire.encode(.event(code: events[0].code, parameters: events[0].parameters)))
    }

    @Test func dataBeyond31BytesIsCutAndNothingIsReportedWhileTheScanIsOff() {
        let rig = rig()
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(1)))
        #expect(rig.events().isEmpty)
        scanning(rig)
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(1), data: [UInt8](repeating: 5, count: 40)))
        #expect(rig.events()[0].parameters[10] == 31)
        rig.command(0x200c, [0, 0])
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(2)))
        #expect(rig.events().isEmpty)
    }

    @Test func theKindOfAdvertisementDecidesTheEventTypeAndAnActiveScanAddsItsScanResponse() throws {
        let peer = HciAddress(type: 1, bytes: sourceAddress)
        let response: [UInt8] = [3, 9, 0x41, 0x42]
        let cases: [(name: String, report: HciAdvertisingReport)] = [
            ("host-event-le-advertising-report-active-connectable-with-response", report(peer, response: response)),
            ("host-event-le-advertising-report-active-connectable-without-response", report(peer)),
            ("host-event-le-advertising-report-active-scannable", report(peer, connectable: false, response: response)),
            ("host-event-le-advertising-report-active-nonconnectable", report(peer, connectable: false)),
        ]
        for (name, advertisement) in cases {
            let rig = rig()
            scanning(rig, active: true)
            rig.controller.linkAdvertisement(advertisement)
            let events = rig.events()
            #expect(events.count == 1, "\(name)")
            let golden = try BluetoothFixture.bytes(name)
            #expect(
                events.first.map { BluetoothWire.encode(.event(code: $0.code, parameters: $0.parameters)) } == golden, "\(name)")
        }
    }

    @Test func aPassiveScanReportsEachAdvertisementOnceAndNeverAScanResponse() {
        let rig = rig()
        scanning(rig, active: false)
        let peer = BluetoothRig.peer(1)
        rig.controller.linkAdvertisement(report(peer, response: [3, 9, 0x41, 0x42]))
        rig.controller.linkAdvertisement(report(peer, connectable: false, response: [3, 9, 0x41, 0x42]))
        rig.controller.linkAdvertisement(report(peer, connectable: false))
        let events = rig.events()
        #expect(events.map { $0.parameters[1] } == [1, 1, 1])
        #expect(events.map { $0.parameters[2] } == [0x00, 0x02, 0x03])
    }

    @Test func aScanResponseOver31BytesIsCut() {
        let rig = rig()
        scanning(rig, active: true)
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(1), response: [UInt8](repeating: 7, count: 40)))
        let parameters = rig.events()[0].parameters
        // Two records: the advertisement's (13 bytes) and the response's, 31 bytes of data.
        #expect(parameters[1] == 2)
        #expect(parameters[2 + 13 + 8] == 31)
    }

    @Test func theTwoReportsOfAnActiveScanAreAdmittedOrDroppedTogether() {
        // The rate: ten reports a second for a peer, and a pair costs two.
        let rate = rig()
        scanning(rate, active: true)
        let peer = BluetoothRig.peer(1)
        for _ in 0..<7 { rate.controller.linkAdvertisement(report(peer, response: [2, 9, 0x41])) }
        #expect(rate.events().count == 5)
        #expect(rate.controller.counters.reportsDroppedByRate == 4)
        // A single report of another peer is not affected.
        rate.controller.linkAdvertisement(report(BluetoothRig.peer(2), connectable: false))
        #expect(rate.events().count == 1)
        // The output: a pair is dropped as one when the guest has not read 64 KiB.
        let output = rig()
        scanning(output, active: true)
        while output.controller.outputByteCount < BluetoothLimits.outboundForReports { output.send(.command(opcode: 0x1002, parameters: [])) }
        output.controller.linkAdvertisement(report(peer, response: [2, 9, 0x41]))
        #expect(output.controller.counters.reportsDroppedByOutput == 2)
        // The duplicate filter: the second sighting of an address is dropped as a pair.
        let filtered = rig()
        scanning(filtered, active: true, duplicates: true)
        for _ in 0..<3 { filtered.controller.linkAdvertisement(report(peer, response: [2, 9, 0x41])) }
        #expect(filtered.events().count == 1)
        filtered.controller.linkAdvertisement(report(BluetoothRig.peer(2), response: [2, 9, 0x41]))
        #expect(filtered.events().count == 1)
    }

    @Test func theAcceptListFiltersWhenThePolicyIsOne() {
        let rig = rig()
        let wanted = BluetoothRig.peer(1)
        rig.command(0x2011, BluetoothRig.acceptEntry(wanted))
        scanning(rig, policy: 1)
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(2)))
        rig.controller.linkAdvertisement(report(wanted))
        let events = rig.events()
        #expect(events.count == 1)
        #expect(Array(events[0].parameters[4..<10]) == wanted.bytes)
    }

    @Test func theDuplicateFilterPassesEachAddressOncePerScan() {
        let rig = rig()
        scanning(rig, active: true, duplicates: true)
        let peer = BluetoothRig.peer(1)
        for _ in 0..<3 { rig.controller.linkAdvertisement(report(peer, response: [2, 9, 0x41])) }
        #expect(rig.events().count == 1)  // the advertisement and its response, once
        // Enabling the scan again starts a new filter.
        rig.command(0x200c, [1, 1])
        rig.controller.linkAdvertisement(report(peer))
        #expect(rig.events().count == 1)
        // Without the filter the same report passes again.
        rig.command(0x200c, [1, 0])
        rig.controller.linkAdvertisement(report(peer))
        rig.controller.linkAdvertisement(report(peer))
        #expect(rig.events().count == 2)
    }

    @Test func theDuplicateFilterHolds256EntriesAndForgetsTheOldest() {
        let rig = rig()
        scanning(rig, duplicates: true)
        for number in 0..<BluetoothLimits.duplicateFilter {
            if number % 90 == 0 { rig.advance(milliseconds: 1000) }
            rig.controller.linkAdvertisement(report(BluetoothRig.peer(number)))
        }
        #expect(rig.controller.state.duplicates.count == BluetoothLimits.duplicateFilter)
        rig.advance(milliseconds: 1000)
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(1000)))
        #expect(rig.controller.state.duplicates.count == BluetoothLimits.duplicateFilter)
        _ = rig.events()
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(1)))  // still known
        #expect(rig.events().isEmpty)
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(0)))  // the oldest was forgotten
        #expect(rig.events().count == 1)
    }

    @Test func noMoreThanTenReportsAPeerAndAHundredInAllPassInASecond() {
        let rig = rig()
        scanning(rig)
        for _ in 0..<25 { rig.controller.linkAdvertisement(report(BluetoothRig.peer(1))) }
        #expect(rig.events().count == 10)
        #expect(rig.controller.counters.reportsDroppedByRate == 15)
        rig.advance(milliseconds: 1000)
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(1)))
        #expect(rig.events().count == 1)
        rig.advance(milliseconds: 1000)
        for round in 0..<10 {
            for number in 10..<60 { rig.controller.linkAdvertisement(report(BluetoothRig.peer(number + round))) }
        }
        #expect(rig.events().count == 100)
    }

    @Test func theReportBudgetsAreTheTrailingSecondNotAFixedWindow() {
        let rig = rig()
        scanning(rig)
        let peer = BluetoothRig.peer(1)
        rig.controller.linkAdvertisement(report(peer))
        rig.advance(milliseconds: 950)
        for _ in 0..<9 { rig.controller.linkAdvertisement(report(peer)) }
        #expect(rig.events().count == 10)
        // A second after the first: only that one has left the trailing second, so one more passes.
        rig.advance(milliseconds: 50)
        for _ in 0..<10 { rig.controller.linkAdvertisement(report(peer)) }
        #expect(rig.events().count == 1)
        rig.advance(milliseconds: 950)
        for _ in 0..<10 { rig.controller.linkAdvertisement(report(peer)) }
        #expect(rig.events().count == 9)
        // The same holds for all peers together: 100 in any second.
        let other = BluetoothRig.peer(2)
        rig.advance(milliseconds: 2000)
        rig.controller.linkAdvertisement(report(other))
        rig.advance(milliseconds: 999)
        for number in 3..<102 { rig.controller.linkAdvertisement(report(BluetoothRig.peer(number))) }
        #expect(rig.events().count == 100)
        rig.advance(milliseconds: 1)
        for number in 200..<300 { rig.controller.linkAdvertisement(report(BluetoothRig.peer(number))) }
        #expect(rig.events().count == 1)
    }

    @Test func theReportBudgetsSurviveResetOpenAndAClosedStream() {
        let actions: [(String, (BluetoothRig) -> Void)] = [
            ("reset", { $0.command(0x0c03) }),
            ("open", { rig in rig.send(.control(.open, body: [])); _ = rig.events() }),
            ("reopen", { $0.reopen() }),
        ]
        for (name, action) in actions {
            let rig = rig()
            scanning(rig)
            let peer = BluetoothRig.peer(1)
            for _ in 0..<10 { rig.controller.linkAdvertisement(report(peer)) }
            #expect(rig.events().count == 10, "\(name)")
            action(rig)
            rig.setMasks()
            scanning(rig)
            // The radio's start waits for the half second since the last one; the second is not over.
            rig.advance(milliseconds: 500)
            rig.controller.linkAdvertisement(report(peer))
            #expect(rig.events().isEmpty, "\(name)")
            #expect(rig.controller.counters.reportsDroppedByRate == 1, "\(name)")
            // A second after the first reports, the budget is there again.
            rig.advance(milliseconds: 500)
            rig.controller.linkAdvertisement(report(peer))
            #expect(rig.events().count == 1, "\(name)")
        }
    }

    @Test func aSightingWhileTheRadiosRestartIsDeferredIsNotReported() {
        let rig = rig()
        scanning(rig)
        rig.command(0x200c, [0, 0])
        rig.command(0x200c, [1, 0])
        // The guest's scan is on, and the radio's start has not come: what the layer still says is not a report.
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(1)))
        #expect(rig.events().isEmpty)
        #expect(rig.controller.counters.reportsDroppedByRate == 0)
        rig.advance(milliseconds: 500)
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(1)))
        #expect(rig.events().count == 1)
    }

    @Test func reportsAreDroppedWhileTheGuestHasNotReadMuchAndNothingElseIsLost() {
        let rig = rig()
        scanning(rig)
        // About 64 KiB waits unread: the answers of Read Local Supported Commands.
        while rig.controller.outputByteCount < BluetoothLimits.outboundForReports { rig.send(.command(opcode: 0x1002, parameters: [])) }
        let waiting = rig.controller.outputByteCount
        rig.controller.linkAdvertisement(report(BluetoothRig.peer(1)))
        #expect(rig.controller.outputByteCount == waiting)
        #expect(rig.controller.counters.reportsDroppedByOutput == 1)
        // A command is still answered.
        rig.send(.command(opcode: 0x0c03, parameters: []))
        #expect(rig.controller.outputByteCount > waiting)
        #expect(rig.controller.violation == nil)
    }

    @Test func aGuestThatReadsNothingIsClosedWhenTheOutputReaches256KiB() {
        let rig = rig()
        var sent = 0
        while rig.controller.violation == nil, sent < 100_000 {
            rig.send(.command(opcode: 0x1002, parameters: []))
            sent += 1
            #expect(rig.controller.outputByteCount <= BluetoothLimits.outbound)
        }
        #expect(rig.controller.violation == .outboundOverflow)
        #expect(sent > BluetoothLimits.outbound / 80)
        #expect(rig.controller.outputByteCount == 0)
    }

    // MARK: The seam: re-entrancy, attempts, wanted addresses, back-pressure

    @Test func aLayerThatCallsBackInsideItsCallsIsCountedAndItsCallsRunAfterwardsInOrder() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let handle = rig.connect(BluetoothRig.peer(1))!
        // The layer drops the link from inside sendACL (an L2CAP rule): the credit is not returned after the
        // Disconnection Complete, and the guest sees the disconnection once.
        rig.link.reenter = { [unowned rig] call in
            if case .acl = call { rig.controller.linkDisconnected(handle: handle, reason: 0x13) }
        }
        rig.send(.acl(handleAndFlags: handle, data: [1, 2, 3]))
        rig.advance(milliseconds: 20)
        #expect(rig.events() == [BluetoothEvent(code: 0x05, parameters: [0, 1, 0, 0x13])])
        #expect(rig.controller.counters.layerReentries == 1)
        #expect(rig.controller.state.creditsInUse == 0)
        #expect(rig.controller.state.links.isEmpty)
        // The calls made inside one layer call run in the order they were made, after it returns.
        let second = rig.connect(BluetoothRig.peer(2))!
        rig.link.reenter = { [unowned rig] call in
            guard case .acl = call else { return }
            rig.controller.linkRSSI(handle: second, rssi: -10)
            rig.controller.linkRSSI(handle: second, rssi: -20)
            #expect(rig.controller.state.links[second]?.rssi == 127)  // not yet run
        }
        rig.send(.acl(handleAndFlags: second, data: [1]))
        #expect(rig.controller.state.links[second]?.rssi == -20)
        #expect(rig.controller.counters.layerReentries == 3)
    }

    @Test func aSuccessFromInsideALayerCallAnswersNilAndIsNotReported() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let peer = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(peer)
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        var answer: UInt16?? = .none
        rig.link.reenter = { [unowned rig] call in
            guard case .cancelConnect = call, let attempt = rig.link.lastAttempt(for: peer) else { return }
            answer = .some(rig.controller.linkConnected(attempt))
        }
        // LE Create Connection Cancel: Command Complete, then 0x02, and no second completion.
        let events = rig.command(0x200e)
        #expect(events.count == 2)
        #expect(events[0].isComplete && events[0].status == 0)
        #expect(events[1].subevent == 0x01 && events[1].parameters[1] == 0x02)
        #expect(answer == .some(nil))
        #expect(rig.controller.counters.layerReentries == 1)
        #expect(rig.controller.state.links.isEmpty)
    }

    @Test func aSuccessFromInsideConnectIsRefusedAndTheAttemptCountsAsFailedAtTheDrain() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let peer = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(peer)
        var answers: [UInt16?] = []
        // The layer connects at once and reports it from inside connect: each answer is nil, and the attempt is failed.
        rig.link.reenter = { [unowned rig] call in
            guard case .connect(let address, true) = call, let attempt = rig.link.lastAttempt(for: address) else { return }
            answers.append(rig.controller.linkConnected(attempt))
        }
        let started = rig.now
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        func connects() -> Int { rig.layerCalls.filter { $0 == .connect(peer, known: true) }.count }
        #expect(answers == [nil] && connects() == 1)
        #expect(rig.controller.counters.layerReentries == 1)  // the misuse is counted
        #expect(rig.controller.state.pending?.candidates.first?.state == .waiting(started + 1000 * BluetoothLimits.nanosecondsPerMillisecond))
        #expect(rig.controller.state.pending?.candidates.first?.failures == 1)
        #expect(rig.events().isEmpty)
        // It waits a second, and is asked again with a new attempt.
        rig.advance(milliseconds: 999)
        #expect(connects() == 1)
        rig.advance(milliseconds: 1)
        #expect(connects() == 2 && answers.count == 2)
        // And two seconds after that, a third time; its failure ends the procedure naming the peer.
        rig.advance(milliseconds: 1999)
        #expect(connects() == 2)
        let events: [BluetoothEvent]
        rig.advance(milliseconds: 1)
        events = rig.events()
        #expect(connects() == 3 && answers == [nil, nil, nil])
        #expect(rig.now == started + 3000 * BluetoothLimits.nanosecondsPerMillisecond)
        #expect(events.count == 1 && events[0].subevent == 0x01 && events[0].parameters[1] == 0x3e)
        #expect(Array(events[0].parameters[6..<12]) == peer.bytes)
        #expect(rig.controller.state.pending == nil && rig.controller.state.links.isEmpty)
        #expect(rig.controller.nextDeadline == nil)
        #expect(rig.link.calls.last == .setWanted([]))
    }

    @Test func moreThan64CallsFromInsideALayerCallAreASeamFaultThatClosesTheStream() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.link.reenter = { [unowned rig] call in
            guard case .acl = call else { return }
            for _ in 0..<BluetoothLimits.deferredLayerCalls { rig.controller.linkRSSI(handle: handle, rssi: -1) }
        }
        rig.send(.acl(handleAndFlags: handle, data: [1]))
        #expect(rig.controller.violation == nil)
        #expect(rig.closes.isEmpty)
        rig.link.reenter = { [unowned rig] call in
            guard case .acl = call else { return }
            for _ in 0...BluetoothLimits.deferredLayerCalls { rig.controller.linkRSSI(handle: handle, rssi: -1) }
        }
        rig.send(.acl(handleAndFlags: handle, data: [1]))
        #expect(rig.controller.violation == .seamFault)
        #expect(rig.closes == [.seamFault])
    }

    @Test func aLayerThatReportsTheSightingOfItsOwnPeerFromInsideConnectEndsInASeamFault() {
        // Connect to a peer the layer does not know reports the peer's advertisement at once; each report asks again.
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let peer = BluetoothRig.peer(1)
        var connects = 0
        rig.link.reenter = { [unowned rig] call in
            guard case .connect(let address, _) = call, connects < 5000 else { return }
            connects += 1
            rig.controller.linkAdvertisement(HciAdvertisingReport(address: address, connectable: true, data: []))
        }
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        // The call returned: the sixty-fifth deferral closes the stream, and nothing spins.
        #expect(rig.controller.violation == .seamFault)
        #expect(rig.closes == [.seamFault])
        #expect(connects == BluetoothLimits.deferredLayerCalls + 1)
        #expect(rig.controller.counters.layerReentries == BluetoothLimits.deferredLayerCalls + 1)
        #expect(rig.controller.deferredCalls.isEmpty)
    }

    @Test func callsDeferredWhileTheQueueRunsCountTowardTheSameSixtyFour() {
        // Each drained sighting asks again and defers one more; the count runs through the drain, not per queue length.
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let peer = BluetoothRig.peer(1)
        var deferrals = 0
        rig.link.reenter = { [unowned rig] call in
            guard case .connect(let address, _) = call, deferrals < BluetoothLimits.deferredLayerCalls else { return }
            deferrals += 1
            rig.controller.linkAdvertisement(HciAdvertisingReport(address: address, connectable: true, data: []))
        }
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        // Exactly 64 deferrals in one drain are within the bound: the last one's connect asks nothing more.
        #expect(rig.controller.violation == nil)
        #expect(rig.controller.counters.layerReentries == BluetoothLimits.deferredLayerCalls)
        #expect(rig.closes.isEmpty)
    }

    @Test func eachGuestFrameDrainsTheCallsItDeferredAndTheCountStartsAgain() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let first = rig.connect(BluetoothRig.peer(1))!
        let second = rig.connect(BluetoothRig.peer(2))!
        // Two frames in one receive, each of which makes the layer defer forty calls: eighty in one entry point.
        rig.link.reenter = { [unowned rig] call in
            guard case .acl(let handle, _, _) = call else { return }
            for _ in 0..<40 { rig.controller.linkRSSI(handle: handle, rssi: handle == first ? -11 : -22) }
        }
        let frames = [first, second].flatMap { BluetoothWire.encode(guest: .acl(handleAndFlags: $0, data: [1])) }
        rig.controller.receive(frames)
        #expect(rig.controller.violation == nil)
        #expect(rig.controller.counters.layerReentries == 80)
        #expect(rig.controller.state.links[first]?.rssi == -11 && rig.controller.state.links[second]?.rssi == -22)
    }

    @Test func aResultTheLayerSuppliesInsideACallIsSeenByTheNextCommandOfTheSameReceive() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.link.reenter = { [unowned rig] call in
            if case .readRSSI(let which) = call { rig.controller.linkRSSI(handle: which, rssi: -43) }
        }
        let read = BluetoothWire.encode(guest: .command(opcode: 0x1405, parameters: HciEvents.le16(handle)))
        rig.controller.receive(read + read)
        let answers = rig.events().filter { $0.opcode == 0x1405 }
        #expect(answers.count == 2)
        // The first read could only say what was known; the second, in the same receive, sees what the first brought.
        #expect(answers.first?.returned.last == 127)
        #expect(answers.last?.returned.last == UInt8(bitPattern: -43))
    }

    @Test func aResultForAnAttemptThatIsNotLiveIsInertAfterACancelAResetAClosedAndAStreamClose() {
        let peer = BluetoothRig.peer(1)
        // Each way the first attempt ends, then a second attempt to the same peer that the late results must not touch.
        let ends: [(String, (BluetoothRig) -> Void)] = [
            ("cancel", { $0.command(0x200e) }),
            ("reset", { $0.command(0x0c03) }),
            ("closed", { $0.send(.control(.closed, body: [])); $0.send(.control(.open, body: [])); _ = $0.events() }),
            ("reopen", { $0.reopen() }),
        ]
        for (name, end) in ends {
            let rig = rig()
            rig.link.knownPeers.insert(peer)
            rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
            let first = rig.link.lastAttempt(for: peer)!
            end(rig)
            rig.setMasks()
            rig.link.clearCalls()
            rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
            let second = rig.link.lastAttempt(for: peer)!
            #expect(second != first && second.raw > first.raw, "\(name)")
            // The late results of the first: a failure ends nothing, a success is answered nil and not reported.
            rig.controller.linkConnectFailed(first)
            #expect(rig.events().isEmpty, "\(name)")
            #expect(rig.controller.linkConnected(first) == nil, "\(name)")
            #expect(rig.events().isEmpty, "\(name)")
            #expect(rig.controller.state.links.isEmpty, "\(name)")
            // The second is still the procedure, and wins.
            #expect(rig.controller.linkConnected(second) == 1, "\(name)")
            #expect(rig.events().count == 1, "\(name)")
        }
    }

    @Test func eachConnectIsANewAttemptAndTheNumbersOnlyRise() {
        let rig = rig()
        let peers = (1...3).map { BluetoothRig.peer($0) }
        for peer in peers { rig.link.knownPeers.insert(peer) }
        var seen: [UInt32] = []
        for peer in peers {
            rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
            seen.append(rig.link.lastAttempt(for: peer)!.raw)
            rig.command(0x200e)
            rig.command(0x0c03)
        }
        #expect(seen == seen.sorted() && Set(seen).count == 3)
    }

    @Test func anAttemptNumberIsNeverUsedTwiceInARunAndTheLastOneEndsTheStream() {
        let rig = rig()
        let a = BluetoothRig.peer(1), b = BluetoothRig.peer(2)
        rig.link.knownPeers.formUnion([a, b])
        rig.command(0x200d, BluetoothRig.createConnection(peer: a))
        let old = rig.link.lastAttempt(for: a)!
        rig.command(0x200e)
        // The numbers run out after the one that is 2^32 - 1: no wrap to 1, which the old attempt still carries.
        rig.controller.nextAttempt = .init(UInt32.max)
        rig.command(0x200d, BluetoothRig.createConnection(peer: b))
        #expect(rig.link.lastAttempt(for: b)?.raw == UInt32.max)
        rig.command(0x200e)
        rig.link.clearCalls()
        rig.command(0x200d, BluetoothRig.createConnection(peer: b))
        #expect(rig.controller.violation == .seamFault)
        #expect(rig.closes == [.seamFault])
        #expect(rig.layerCalls.filter { if case .connect = $0 { return true } else { return false } }.isEmpty)
        let numbers = rig.link.attempts.map(\.attempt.raw)
        #expect(Set(numbers).count == numbers.count)
        // A late success of the old attempt matches nothing.
        #expect(rig.controller.linkConnected(old) == nil)
        #expect(rig.controller.state.links.isEmpty)
    }

    @Test func theScriptedLayersAttemptHistoryIsBoundedWhateverTheRunAsks() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        for _ in 0..<(ScriptedHciLink.attemptHistory * 4) {
            rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
            rig.command(0x200e)
            rig.link.clearCalls()
        }
        #expect(rig.link.attempts.count == ScriptedHciLink.attemptHistory)
        // The newest are the ones kept, in order, and the latest of a peer is still found.
        let numbers = rig.link.attempts.map(\.attempt.raw)
        #expect(numbers == numbers.sorted() && Set(numbers).count == numbers.count)
        #expect(rig.link.lastAttempt(for: peer)?.raw == numbers.last)
        #expect(numbers.last == UInt32(ScriptedHciLink.attemptHistory * 4))
    }

    @Test func aCancelNamesTheAddressOfAnAttemptThatIsStillLiveWhateverTheHistoryHolds() {
        let rig = rig()
        let a = BluetoothRig.peer(1), b = BluetoothRig.peer(2)
        for peer in [a, b] { rig.command(0x2011, BluetoothRig.acceptEntry(peer)) }
        rig.link.knownPeers.insert(a)
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
        // A is asked and stays live while the lookups of B (which the layer does not know) fill the history.
        for _ in 0..<(ScriptedHciLink.attemptHistory + 8) {
            rig.controller.linkAdvertisement(HciAdvertisingReport(address: b, connectable: true, data: []))
        }
        #expect(rig.link.attempts.count == ScriptedHciLink.attemptHistory)
        #expect(!rig.link.attempts.contains { $0.address == a })
        #expect(rig.link.lastAttempt(for: a) != nil)
        rig.link.clearCalls()
        rig.command(0x200e)
        #expect(rig.layerCalls.contains(.cancelConnect(a)))
        #expect(!rig.layerCalls.contains(.cancelConnect(HciAddress(type: 0, bytes: []))))
    }

    @Test func theLayerIsToldWhatTheProcedureWantsAndWhenItEnds() {
        let a = BluetoothRig.peer(1), b = BluetoothRig.peer(2), c = BluetoothRig.peer(3)
        func started(policy: UInt8 = 1) -> BluetoothRig {
            let rig = rig()
            for peer in [a, b] { rig.command(0x2011, BluetoothRig.acceptEntry(peer)) }
            rig.link.knownPeers.formUnion([b])
            rig.link.clearCalls()
            rig.command(0x200d, BluetoothRig.createConnection(peer: c, policy: policy))
            return rig
        }
        // The accept list is wanted at once; A is not known (no attempt is live for it), B is asked.
        let unknown = started()
        #expect(unknown.link.calls == [.setWanted([a, b]), .connect(a, known: false), .connect(b, known: true)])
        // A cancel ends the attempts and then the wanting.
        unknown.link.clearCalls()
        unknown.command(0x200e)
        #expect(unknown.link.calls == [.cancelConnect(b), .setWanted([])])
        // A winner cancels the others, and the procedure wants nothing.
        let winner = started()
        winner.link.knownPeers.insert(a)
        winner.controller.linkAdvertisement(HciAdvertisingReport(address: a, connectable: true, data: []))
        winner.link.clearCalls()
        #expect(winner.connected(b) == 1)
        #expect(winner.link.calls == [.cancelConnect(a), .setWanted([])])
        // The end of every candidate is the failure 0x3E, and the procedure wants nothing.
        let failed = rig()
        failed.link.knownPeers.insert(b)
        failed.command(0x200d, BluetoothRig.createConnection(peer: b))
        failed.link.clearCalls()
        for _ in 0..<3 {
            failed.connectFailed(b)
            failed.advance(milliseconds: 2000)
        }
        #expect(failed.link.calls.last == .setWanted([]))
        #expect(failed.events().contains { $0.subevent == 0x01 && $0.parameters[1] == 0x3e })
        // A Reset and a close of the stream end it too, and with no procedure they tell the layer nothing more.
        let reset = started()
        reset.link.clearCalls()
        reset.command(0x0c03)
        #expect(reset.link.calls == [.setWanted([]), .reset])
        reset.link.clearCalls()
        reset.command(0x0c03)
        #expect(reset.link.calls == [.reset])
        let closed = started()
        closed.link.clearCalls()
        closed.controller.streamClosed()
        #expect(closed.link.calls == [.setWanted([]), .reset])
        // A direct connect wants its one peer.
        let direct = rig()
        direct.link.clearCalls()
        direct.command(0x200d, BluetoothRig.createConnection(peer: c))
        #expect(direct.link.calls == [.setWanted([c]), .connect(c, known: false)])
    }

    @Test func aSlowGuestIsNeverClosedAndTheLayersDataWaitsInTheLayer() {
        // The bridge: 10 MiB of 500-byte notifications, held in order when refused, offered again after outputRoom.
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        var queue: [[UInt8]] = []
        var produced = 0, delivered = 0, roomCalls = 0, refusals = 0, peak = 0
        var refused = false
        func offer() {
            while !refused, let pdu = queue.first {
                guard rig.controller.linkACL(handle: handle, pdu: pdu) else {
                    // Kept, in its order, until the controller says there is room.
                    refusals += 1
                    refused = true
                    return
                }
                queue.removeFirst()
                delivered += pdu.count
            }
        }
        let total = 10 * 1024 * 1024
        var step = 0
        while produced < total {
            let pdu = [UInt8](repeating: UInt8(step & 0xff), count: 500)
            produced += pdu.count
            queue.append(pdu)
            offer()
            step += 1
            // The guest reads 1 KiB for every ten PDUs; the layer posts its offer after the controller said there is room.
            if step % 10 == 0 {
                rig.controller.consumeOutput(1024)
                if rig.link.calls.contains(.outputRoom) {
                    rig.link.clearCalls()
                    roomCalls += 1
                    refused = false
                    offer()
                }
            }
            peak = max(peak, rig.controller.outputByteCount)
            #expect(rig.controller.violation == nil)
            if rig.controller.violation != nil { return }
        }
        #expect(peak <= BluetoothLimits.outboundForLayer + 520)
        #expect(refusals > 0 && roomCalls > 0)
        #expect(delivered + queue.reduce(0) { $0 + $1.count } == produced)
        #expect(rig.controller.counters.aclRefused == refusals)
        #expect(rig.closes.isEmpty)
    }

    // MARK: A mandatory event that does not fit

    @Test func aCreateConnectionWhoseStatusDoesNotFitStartsNothingAfterTheReset() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(peer)
        rig.fillOutput()
        rig.link.clearCalls()
        rig.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: peer)))
        #expect(rig.controller.violation == .outboundOverflow)
        #expect(rig.layerCalls == [.reset])
        #expect(rig.controller.nextDeadline == nil)
        #expect(rig.controller.memoryUse < 8192)
    }

    @Test func aConnectionWhoseCompletionDoesNotFitReturnsNoHandleForTheLinkTheResetRemoved() {
        let rig = rig()
        let peer = BluetoothRig.peer(2)
        rig.link.knownPeers.insert(peer)
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        rig.fillOutput()
        rig.link.clearCalls()
        #expect(rig.connected(peer) == nil)
        #expect(rig.controller.violation == .outboundOverflow)
        #expect(rig.layerCalls == [.reset])
        #expect(rig.controller.counters.linksOpened == 1)
    }

    @Test func aDisconnectWhoseStatusDoesNotFitDoesNotAskTheLayerToDisconnectAfterTheReset() {
        let rig = rig()
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.fillOutput()
        rig.link.clearCalls()
        rig.send(.command(opcode: 0x0406, parameters: HciEvents.le16(handle) + [0x13]))
        #expect(rig.controller.violation == .outboundOverflow)
        #expect(rig.layerCalls == [.reset])
    }

    @Test func anInquiryWhoseStatusDoesNotFitLeavesNoTimerBehind() {
        let rig = rig()
        rig.fillOutput()
        rig.send(.command(opcode: 0x0401, parameters: [0x33, 0x8b, 0x9e, 1, 0]))
        #expect(rig.controller.violation == .outboundOverflow)
        #expect(rig.controller.nextDeadline == nil)
    }

    @Test func everyCloseReachesTheOwnerOnceWhateverRaisedIt() {
        // From the layer below: a disconnection that does not fit.
        let fromLayer = rig()
        let handle = fromLayer.connect(BluetoothRig.peer(1))!
        fromLayer.fillOutput()
        fromLayer.controller.linkDisconnected(handle: handle, reason: 0x08)
        #expect(fromLayer.controller.violation == .outboundOverflow)
        #expect(fromLayer.closes == [.outboundOverflow])
        // From the layer below, with a mandatory event.
        let fromEvent = rig()
        fromEvent.link.knownPeers.insert(BluetoothRig.peer(9))
        fromEvent.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(9)))
        fromEvent.fillOutput()
        #expect(fromEvent.connected(BluetoothRig.peer(9)) == nil)
        #expect(fromEvent.closes == [.outboundOverflow])
        // From the guest's bytes, and from the timer.
        let fromBytes = rig()
        fromBytes.controller.receive([0x03, 0, 0, 0, 0])
        fromBytes.controller.receive([0x03, 0, 0, 0, 0])
        #expect(fromBytes.closes == [.unknownFrameType])
        let fromTimer = BluetoothRig(open: false)
        fromTimer.controller.streamOpened()
        fromTimer.advance(milliseconds: 5000)
        #expect(fromTimer.closes == [.helloTimeout])
        // The owner closing the stream is not a close of the controller's making.
        let byOwner = rig()
        byOwner.controller.streamClosed()
        #expect(byOwner.closes.isEmpty)
    }

    @Test func nothingTheLayerSaysFromInsideResetOutlivesTheCloseAndHoldsTheController() {
        weak var weakController: HciController?
        do {
            let link = ScriptedHciLink()
            let controller = HciController(address: BluetoothRig.localAddress, link: link, clock: { 1 })
            weakController = controller
            link.events = controller
            controller.assertsOnReentry = false
            controller.streamOpened()
            controller.receive(BluetoothWire.hello)
            controller.receive(BluetoothWire.encode(guest: .control(.open, body: [])))
            link.reenter = { [weak controller] call in
                if case .reset = call { controller?.linkRSSI(handle: 1, rssi: -1) }
            }
            controller.streamClosed()
            #expect(controller.counters.layerReentries == 1)
            #expect(controller.deferredCalls.isEmpty)
        }
        #expect(weakController == nil)
    }

    @Test func aSeamFaultInsideTheOpensResetStandsAndTheOwnerIsToldOnceAfterTheOpen() {
        let rig = BluetoothRig(open: false)
        rig.controller.assertsOnReentry = false
        rig.link.reenter = { [unowned rig] call in
            guard case .reset = call else { return }
            for _ in 0...BluetoothLimits.deferredLayerCalls { rig.controller.linkRSSI(handle: 1, rssi: -1) }
        }
        var seenByOwner: [(violation: BluetoothViolation?, open: Bool)] = []
        rig.controller.onClose = { [unowned rig] reason in
            seenByOwner.append((rig.controller.violation, rig.controller.streamOpen))
            rig.closes.append(reason)
        }
        rig.controller.streamOpened()
        #expect(rig.controller.violation == .seamFault)
        #expect(rig.closes == [.seamFault])
        // The owner is told when the open is complete, and closing the stream then is an ordinary close.
        #expect(seenByOwner.count == 1 && seenByOwner[0].violation == .seamFault && seenByOwner[0].open)
        #expect(rig.controller.outputByteCount == 0)
        #expect(rig.controller.counters.violationCloses[.seamFault] == 1)
        rig.link.reenter = nil
        rig.controller.streamClosed()
        #expect(rig.controller.counters.otherCloses == 0 && rig.closes == [.seamFault])
        // The next stream, opened with a layer that behaves, starts clean.
        rig.controller.streamOpened()
        #expect(rig.controller.violation == nil)
        #expect(rig.controller.outputByteCount == BluetoothLimits.helloBytes)
    }

    @Test func aSeamFaultInsideTheLayersAclCallQueuesNoCreditForTheLinkTheResetRemoved() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.link.reenter = { [unowned rig] call in
            guard case .acl = call else { return }
            for _ in 0...BluetoothLimits.deferredLayerCalls { rig.controller.linkRSSI(handle: handle, rssi: -1) }
        }
        rig.send(.acl(handleAndFlags: handle, data: [1]))
        #expect(rig.closes == [.seamFault])
        #expect(rig.controller.state.links.isEmpty)
        #expect(rig.controller.state.returnQueue.isEmpty)
        #expect(rig.controller.state.creditDeadline == nil)
        #expect(rig.controller.state.creditsInUse == 0)
        #expect(rig.controller.nextDeadline == nil)
    }

    @Test func aSeamFaultWhileTheWinnerCancelsTheOthersOpensNoLinkAndCountsNone() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let a = BluetoothRig.peer(1), b = BluetoothRig.peer(2)
        for peer in [a, b] {
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            rig.link.knownPeers.insert(peer)
        }
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(99), policy: 1))
        rig.link.reenter = { [unowned rig] call in
            guard case .cancelConnect = call else { return }
            for _ in 0...BluetoothLimits.deferredLayerCalls { rig.controller.linkRSSI(handle: 1, rssi: -1) }
        }
        #expect(rig.connected(a) == nil)
        #expect(rig.closes == [.seamFault])
        #expect(rig.controller.state.links.isEmpty)
        #expect(rig.controller.counters.linksOpened == 0)
        #expect(rig.controller.state.pending == nil)
    }

    @Test func aSeamFaultWhileTheWinnerClearsTheWantedSetOpensNoLinkAndCountsNone() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let peer = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(peer)
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        // The layer's answer to "nothing is wanted" is more calls than the bound allows.
        rig.link.reenter = { [unowned rig] call in
            guard case .setWanted(let wanted) = call, wanted.isEmpty else { return }
            for _ in 0...BluetoothLimits.deferredLayerCalls { rig.controller.linkRSSI(handle: 1, rssi: -1) }
        }
        #expect(rig.connected(peer) == nil)
        #expect(rig.closes == [.seamFault])
        #expect(rig.controller.state.links.isEmpty)
        #expect(rig.controller.counters.linksOpened == 0)
        #expect(rig.controller.state.pending == nil)
        #expect(rig.controller.outputByteCount == 0)
    }

    @Test func aHandleIsNeverReturnedForAStreamThatClosedAndTheOwnerIsToldOutsideTheLayersCall() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let peer = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(peer)
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        var insideNotification = false
        var closedInsideNotification = false
        rig.controller.onClose = { [unowned rig] reason in
            closedInsideNotification = closedInsideNotification || insideNotification
            rig.closes.append(reason)
        }
        rig.link.reenter = { [unowned rig] call in
            switch call {
            case .setWanted(let wanted) where wanted.isEmpty:
                // The winner's call is answered with an offer that is refused: the layer is owed a notification.
                _ = rig.controller.linkACL(handle: 1, pdu: [1])
            case .outputRoom:
                // The notification is answered with more calls than the bound allows.
                insideNotification = true
                defer { insideNotification = false }
                for _ in 0...BluetoothLimits.deferredLayerCalls { rig.controller.linkRSSI(handle: 1, rssi: -1) }
            default: break
            }
        }
        let handle = rig.connected(peer)
        #expect(handle == nil)
        #expect(rig.closes == [.seamFault])
        #expect(!closedInsideNotification)
        #expect(rig.controller.state.links.isEmpty)
        #expect(rig.controller.violation == .seamFault)
    }

    @Test func anOfferRefusedDuringTheResetOfAnOpenOrACloseIsOwedNothing() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        var answers: [Bool] = []
        rig.link.reenter = { [unowned rig] call in
            if case .reset = call { answers.append(rig.controller.linkACL(handle: 1, pdu: [1])) }
        }
        rig.link.clearCalls()
        rig.controller.streamClosed()
        #expect(answers == [false])
        rig.controller.streamOpened()
        #expect(answers == [false, false])
        #expect(rig.controller.violation == nil && rig.closes.isEmpty)
        // Reset dropped every link, so no handle is live to offer for: nothing is owed, now or at the next entry point.
        rig.controller.tick()
        #expect(!rig.link.calls.contains(.outputRoom))
        #expect(rig.controller.peekOutput(maxBytes: 64) == BluetoothWire.hello)
        #expect(rig.controller.counters.layerReentries == 2)
    }

    @Test func aSeamFaultInTheFirstCancelOfTheLosersEndsTheWinnerAndAsksNoMoreCancels() {
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let peers = (1...3).map { BluetoothRig.peer($0) }
        for peer in peers {
            rig.command(0x2011, BluetoothRig.acceptEntry(peer))
            rig.link.knownPeers.insert(peer)
            rig.controller.linkAdvertisement(HciAdvertisingReport(address: peer, connectable: true, data: []))
        }
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(9), policy: 1))
        rig.link.clearCalls()
        var cancels = 0
        rig.link.reenter = { [unowned rig] call in
            guard case .cancelConnect = call else { return }
            cancels += 1
            if cancels == 1 { for _ in 0...BluetoothLimits.deferredLayerCalls { rig.controller.linkRSSI(handle: 1, rssi: -1) } }
        }
        #expect(rig.connected(peers[0]) == nil)
        #expect(rig.closes == [.seamFault])
        // The reset ends the other attempts itself; the winner's own loop asked for no more after the fault.
        #expect(cancels == 1)
        #expect(rig.controller.state.links.isEmpty)
        #expect(rig.controller.counters.linksOpened == 0)
    }

    @Test func aWinnerThatReturnsAHandleIsAliveWhenTheLayerLearnsIt() {
        // The same orders without a fault: the handle comes back, after what the layer said while it was made.
        let rig = rig()
        rig.controller.assertsOnReentry = false
        let peer = BluetoothRig.peer(1)
        rig.link.knownPeers.insert(peer)
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
        rig.link.reenter = { [unowned rig] call in
            guard case .setWanted(let wanted) = call, wanted.isEmpty else { return }
            _ = rig.controller.linkACL(handle: 1, pdu: [1])
            rig.controller.linkRSSI(handle: 1, rssi: -33)
        }
        rig.link.clearCalls()
        let handle = rig.connected(peer)
        #expect(handle == 1)
        #expect(rig.controller.state.links[1]?.rssi == -33)
        let notifications = rig.link.calls.filter { $0 == .outputRoom }.count
        #expect(notifications == 1)
        #expect(rig.controller.violation == nil && rig.closes.isEmpty)
        #expect(rig.events().filter { $0.subevent == 0x01 }.count == 1)
    }

    @Test func theOwnerIsToldOnlyOnceTheControllerIsConsistentAgain() {
        let rig = rig()
        var seen: (violation: BluetoothViolation?, output: Int, deadline: UInt64?)?
        rig.controller.onClose = { [unowned rig] _ in
            seen = (rig.controller.violation, rig.controller.outputByteCount, rig.controller.nextDeadline)
        }
        let handle = rig.connect(BluetoothRig.peer(1))!
        rig.fillOutput()
        rig.controller.linkDisconnected(handle: handle, reason: 0x08)
        #expect(seen?.violation == .outboundOverflow)
        #expect(seen?.output == 0)
        #expect(seen?.deadline == nil)
    }

    @Test func aScanHeardForAConnectAloneGivesTheGuestNothing() {
        let rig = rig()
        let peer = BluetoothRig.peer(1)
        rig.command(0x2011, BluetoothRig.acceptEntry(peer))
        rig.command(0x200d, BluetoothRig.createConnection(peer: peer, policy: 1))
        rig.link.knownPeers.insert(peer)
        rig.controller.linkAdvertisement(report(peer))
        #expect(rig.events().isEmpty)
        #expect(rig.layerCalls.contains(.connect(peer, known: true)))
    }

    // MARK: Memory

    @Test func withEveryBoundFullTheControllersAccountingStaysUnderTwoMebibytes() {
        let rig = rig()
        // Four links, sixteen accept-list entries and held packets.
        rig.link.aclDisposition = .held
        for number in 1...4 {
            let handle = rig.connect(BluetoothRig.peer(number))!
            for _ in 0..<4 { rig.send(.acl(handleAndFlags: handle, data: [UInt8](repeating: 1, count: 251))) }
            rig.command(0x0406, HciEvents.le16(handle) + [0x13])  // each fills the hold-off table too
        }
        for number in 1...4 { rig.connect(BluetoothRig.peer(number + 100)) }
        for number in 0..<16 { rig.command(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(200 + number))) }
        // A scan whose duplicate filter is full and whose rate table is full.
        scanning(rig, duplicates: true)
        for number in 0..<400 {
            if number % 100 == 0 { rig.advance(milliseconds: 1000) }
            rig.controller.linkAdvertisement(report(BluetoothRig.peer(300 + number)))
        }
        // A pending connect with its candidates, and an output that the guest does not read.
        rig.command(0x2010)
        while rig.controller.outputByteCount < BluetoothLimits.outbound - 100 { rig.send(.command(opcode: 0x1002, parameters: [])) }
        #expect(rig.controller.outputByteCount > BluetoothLimits.outbound - 200)
        #expect(rig.controller.violation == nil)
        #expect(rig.controller.memoryUse <= BluetoothLimits.memoryCeiling)
        #expect(rig.controller.memoryUse > BluetoothLimits.outbound)
    }

    // MARK: Fuzz

    /// A small deterministic generator, so a failure repeats.
    private struct Generator: RandomNumberGenerator {
        var state: UInt64
        mutating func next() -> UInt64 {
            state = state &* 6_364_136_223_846_793_005 &+ 1_442_695_040_888_963_407
            var value = state
            value ^= value >> 33
            value = value &* 0xff51_afd7_ed55_8ccd
            value ^= value >> 33
            return value
        }
    }

    @Test func randomFramesAndEventsNeverTrapAndEveryCloseIsRecorded() {
        var generator = Generator(state: 20_261_125)
        let rig = rig()
        let opcodes = HciCommandTable.specs.map(\.opcode) + [0x0000, 0x1234, 0xfc01, 0x2032, 0x0407]
        var violations = 0
        var peers = (0..<12).map { BluetoothRig.peer($0) }
        rig.link.knownPeers = Set(peers.prefix(8))
        for step in 0..<30_000 {
            let choice = Int.random(in: 0..<100, using: &generator)
            switch choice {
            case 0..<35:
                let opcode = opcodes.randomElement(using: &generator)!
                let count = Int.random(in: 0...40, using: &generator)
                var parameters = (0..<count).map { _ in UInt8.random(in: 0...255, using: &generator) }
                if let spec = HciCommandTable.byOpcode[opcode], Bool.random(using: &generator), parameters.count < spec.minimumParameters {
                    parameters += [UInt8](repeating: 0, count: spec.minimumParameters - parameters.count)
                }
                rig.controller.receive(BluetoothWire.encode(guest: .command(opcode: opcode, parameters: parameters)))
            case 35..<50:
                let handle = UInt16.random(in: 0...6, using: &generator) | UInt16.random(in: 0...3, using: &generator) << 12
                let count = Int.random(in: 0...260, using: &generator)
                rig.controller.receive(
                    BluetoothWire.encode(
                        guest: .acl(handleAndFlags: handle, data: [UInt8](repeating: 0x55, count: min(count, 251)))))
            case 50..<60:
                rig.controller.receive((0..<Int.random(in: 1...30, using: &generator)).map { _ in UInt8.random(in: 0...255, using: &generator) })
            case 60..<65:
                rig.send(.control(Bool.random(using: &generator) ? .open : .closed, body: []))
            case 65..<80:
                let peer = peers.randomElement(using: &generator)!
                rig.controller.linkAdvertisement(report(peer, connectable: Bool.random(using: &generator), response: [2, 9, 0x41]))
            case 80..<85:
                let peer = peers.randomElement(using: &generator)!
                if let handle = rig.connected(peer) { _ = handle }
            case 85..<88:
                rig.connectFailed(peers.randomElement(using: &generator)!)
            case 88..<92:
                rig.controller.linkDisconnected(handle: UInt16.random(in: 0...6, using: &generator), reason: 0x08)
            case 92..<95:
                rig.controller.linkACL(handle: UInt16.random(in: 0...6, using: &generator), pdu: [UInt8](repeating: 1, count: Int.random(in: 0...700, using: &generator)))
            case 95..<97:
                rig.controller.linkReleaseCredit(handle: UInt16.random(in: 0...6, using: &generator))
            default:
                rig.advance(milliseconds: UInt64.random(in: 0...1500, using: &generator))
            }
            if step % 7 == 0 { rig.controller.consumeOutput(Int.random(in: 0...4000, using: &generator)) }
            #expect(rig.controller.outputByteCount <= BluetoothLimits.outbound)
            #expect(rig.controller.memoryUse <= BluetoothLimits.memoryCeiling)
            if rig.controller.violation != nil {
                violations += 1
                #expect(rig.controller.counters.totalViolationCloses == violations)
                rig.reopen()
                if step % 3 == 0 { peers.shuffle(using: &generator) }
            }
        }
        #expect(violations >= 1)
        #expect(rig.controller.counters.totalViolationCloses == violations)
    }
}
