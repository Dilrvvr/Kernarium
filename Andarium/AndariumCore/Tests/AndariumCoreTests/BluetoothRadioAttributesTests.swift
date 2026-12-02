// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The attribute ids of the radio and the routing of its answers, and the steps of one discovery chain, both over
/// plain tokens: no Core Bluetooth.
struct BluetoothRadioAttributesTests {
    private typealias Attributes = RadioAttributes<Int>
    private typealias Chain = DiscoveryChain<Int>
    private typealias Tree = DiscoveredTree<Int>

    private let link = PeerKey(bytes: [1])
    private let other = PeerKey(bytes: [2])

    /// One service with characteristics of the given tokens, each with one descriptor of token + 100.
    private func tree(_ tokens: [Int], service: Int = 1) -> Tree {
        Tree(
            peerName: "n",
            services: [
                .init(
                    token: service, uuid: BluetoothUUID(short: 0x1234), primary: true,
                    characteristics: tokens.map {
                        .init(token: $0, uuid: BluetoothUUID(short: UInt16($0)), properties: 0x1a,
                              descriptors: [.init(token: $0 + 100, uuid: BluetoothUUID(short: 0x2902))])
                    })
            ])
    }

    private func ids(_ result: Result<AttributeTree, RadioError>) -> [AttributeID] {
        guard case .success(let built) = result else { return [] }
        return built.services.flatMap { $0.characteristics.flatMap { [$0.id] + $0.descriptors.map(\.id) } }
    }

    // MARK: Ids

    @Test func everyAttributeGetsANewIdFromOneCounterForTheRadiosLife() {
        var attributes = Attributes()
        let first = ids(attributes.install(link, tree([10, 11])))
        #expect(first.map(\.raw) == [1, 2, 3, 4])
        let second = ids(attributes.install(link, tree([10, 11])))
        #expect(second.map(\.raw) == [5, 6, 7, 8])
        // Another peer, and the same peer after its link ended: never an id used before.
        let third = ids(attributes.install(other, tree([20])))
        attributes.peerEnded(link)
        let fourth = ids(attributes.install(link, tree([10])))
        #expect(Set(first + second + third + fourth).count == 12)
        #expect(attributes.counters.idsAssigned == 12)
    }

    @Test func theIdsRunOutAndTheDiscoveryIsAnsweredFailed() {
        var attributes = Attributes(firstID: UInt32.max - 2)
        // Two attributes (a characteristic and its descriptor) take the last two ids but one.
        #expect(ids(attributes.install(link, tree([10]))).map(\.raw) == [UInt32.max - 2, UInt32.max - 1])
        // The next one fits exactly the last id, and the one after that nothing.
        let last = Tree(services: [.init(token: 5, uuid: BluetoothUUID(short: 1), primary: true, characteristics: [.init(token: 6, uuid: BluetoothUUID(short: 2), properties: 2)])])
        #expect(ids(attributes.install(other, last)).map(\.raw) == [UInt32.max])
        #expect(attributes.install(other, last) == .failure(.other))
        #expect(attributes.counters.idsExhausted == 1)
        #expect(attributes.install(other, Tree(services: [])) == .success(AttributeTree(peerName: nil, services: [])))
    }

    // MARK: Answers under the id asked

    @Test func aReadIsAnsweredUnderTheIdItWasAskedByAcrossARediscovery() throws {
        var attributes = Attributes(firstID: 5)
        let before = try #require(ids(attributes.install(link, tree([10]))).first)
        #expect(before.raw == 5)
        #expect(attributes.read(link, before).tokenValue == 10)
        // The same object has another id after the rediscovery: the read is still answered under the first.
        let after = try #require(ids(attributes.install(link, tree([10]))).first)
        #expect(after.raw == 7)
        #expect(attributes.valueArrived(10, .value) == .read(before))
        // The old id is gone with its answer: a value now is a notification under the new one.
        #expect(attributes.valueArrived(10, .value) == .notification(after))
        #expect(attributes.read(link, before).isRefusal)
    }

    @Test func writesAndNotifyChangesAreAnsweredUnderTheirOwnIdsOldestFirst() throws {
        var attributes = Attributes(firstID: 1)
        let old = try #require(ids(attributes.install(link, tree([10]))).first)
        #expect(attributes.write(link, old, withResponse: true).tokenValue == 10)
        #expect(attributes.setNotify(link, old, true).tokenValue == 10)
        let new = try #require(ids(attributes.install(link, tree([10]))).first)
        #expect(attributes.write(link, new, withResponse: true).tokenValue == 10)
        #expect(attributes.setNotify(link, new, false).tokenValue == 10)
        #expect(attributes.writeAnswered(10) == old)
        #expect(attributes.writeAnswered(10) == new)
        #expect(attributes.writeAnswered(10) == nil)
        #expect(attributes.notifyAnswered(10) == old)
        #expect(attributes.notifyAnswered(10) == new)
        #expect(attributes.counters.answersUnmatched == 1)
        // A write without a response asks for no answer and holds nothing.
        #expect(attributes.write(link, new, withResponse: false).tokenValue == 10)
        #expect(attributes.writeAnswered(10) == nil)
    }

    @Test func aNotificationComesUnderTheCurrentIdAndAnUnknownTokenIsUnmatched() throws {
        var attributes = Attributes()
        let id = try #require(ids(attributes.install(link, tree([10]))).first)
        #expect(attributes.valueArrived(10, .value) == .notification(id))
        #expect(attributes.valueArrived(99, .value) == .unmatched)
        // A read still answers before the notifications do (Core Bluetooth cannot tell them apart).
        #expect(attributes.read(link, id).tokenValue == 10)
        #expect(attributes.valueArrived(10, .value) == .read(id))
        #expect(attributes.valueArrived(10, .value) == .notification(id))
    }

    @Test func aNotifyOffUnderAnIdTheRadioNoLongerHoldsIsAnsweredWithoutAnError() throws {
        var attributes = Attributes()
        let old = try #require(ids(attributes.install(link, tree([10]))).first)
        _ = attributes.install(link, tree([11]))
        #expect(attributes.setNotify(link, old, false) == .refuse(nil))
        #expect(attributes.setNotify(link, old, true) == .refuse(.other))
        #expect(attributes.read(link, old) == .refuse(.other))
        #expect(attributes.write(link, old, withResponse: true) == .refuse(.other))
        #expect(attributes.setNotify(other, old, false) == .refuse(nil))
        #expect(attributes.counters.unknownIds == 5)
    }

    @Test func theThirtyThirdOperationOfALinkIsRefusedAndCounted() throws {
        var attributes = Attributes()
        let id = try #require(ids(attributes.install(link, tree([10]))).first)
        let places = BluetoothLimits.radioOperationsPerLink
        for _ in 0..<places { #expect(attributes.read(link, id).tokenValue == 10) }
        #expect(attributes.read(link, id) == .refuse(.other))
        #expect(attributes.write(link, id, withResponse: true) == .refuse(.other))
        #expect(attributes.counters.operationsOverLimit == 2)
        // An answer frees a place for the next.
        #expect(attributes.valueArrived(10, .value) == .read(id))
        #expect(attributes.read(link, id).tokenValue == 10)
        // The limit is the link's own.
        let somewhere = try #require(ids(attributes.install(other, tree([20]))).first)
        #expect(attributes.read(other, somewhere).tokenValue == 20)
    }

    @Test func aLinksEndDropsItsOperationsWithoutAnAnswerAndTheStateReturnsToEmpty() throws {
        var attributes = Attributes()
        let id = try #require(ids(attributes.install(link, tree([10, 11]))).first)
        _ = attributes.read(link, id)
        _ = attributes.write(link, id, withResponse: true)
        _ = attributes.setNotify(link, id, true)
        _ = attributes.install(link, tree([10]))
        attributes.peerEnded(link)
        #expect(attributes.valueArrived(10, .value) == .unmatched)
        #expect(attributes.writeAnswered(10) == nil)
        #expect(attributes.notifyAnswered(10) == nil)
        #expect(attributes.stateCount == 0)
        // Only one peer's operations go.
        let kept = try #require(ids(attributes.install(other, tree([20]))).first)
        _ = attributes.read(other, kept)
        attributes.peerEnded(link)
        #expect(attributes.valueArrived(20, .value) == .read(kept))
    }

    @Test func anIdThatOutlivedItsTreeGoesWhenItsLastOperationIsAnswered() throws {
        var attributes = Attributes()
        let id = try #require(ids(attributes.install(link, tree([10]))).first)
        _ = attributes.read(link, id)
        _ = attributes.install(link, tree([]))
        #expect(attributes.valueArrived(10, .value) == .read(id))
        attributes.peerEnded(link)
        #expect(attributes.stateCount == 0)
        // And one whose token is not in the new tree has no current id.
        let again = try #require(ids(attributes.install(link, tree([10]))).first)
        _ = attributes.install(link, tree([11]))
        #expect(attributes.valueArrived(10, .value) == .unmatched)
        #expect(attributes.read(link, again).isRefusal)
    }

    @Test func rediscoveriesAreCountedBySameOrAnotherOrderAndWhatTheyReturned() {
        var attributes = Attributes()
        func services(_ uuids: [UInt16]) -> Tree {
            Tree(services: uuids.map { .init(token: Int($0), uuid: BluetoothUUID(short: $0), primary: true) })
        }
        _ = attributes.install(link, services([0x1800, 0x1801, 0x180d]))
        _ = attributes.install(link, services([0x1800, 0x1801, 0x180d]))
        _ = attributes.install(link, services([0x1801, 0x1800, 0x1812]))
        let counters = attributes.counters
        #expect(counters.rediscoveriesSameOrder == 1)
        #expect(counters.rediscoveriesOtherOrder == 1)
        #expect(counters.discoveriesWithGap == 3)
        #expect(counters.discoveriesWithGatt == 3)
        #expect(counters.discoveriesWithHid == 1)
    }

    @Test func readsRefusedForAuthenticationOrEncryptionAndLaterSucceedingAreCounted() throws {
        var attributes = Attributes()
        let id = try #require(ids(attributes.install(link, tree([10]))).first)
        for outcome in [Attributes.ReadOutcome.attError(0x05), .attError(0x0f), .attError(0x02), .failed, .value, .value] {
            _ = attributes.read(link, id)
            _ = attributes.valueArrived(10, outcome)
        }
        let counters = attributes.counters
        #expect(counters.readsRefusedAuthentication == 1)
        #expect(counters.readsRefusedEncryption == 1)
        #expect(counters.readsSucceededAfterRefusal == 1)
    }

    // MARK: The discovery chain

    private func service(_ token: Int, _ short: UInt16 = 0x1234) -> Chain.ServiceInfo {
        .init(token: token, uuid: BluetoothUUID(short: short))
    }

    private func characteristic(_ token: Int) -> Chain.CharacteristicInfo {
        .init(token: token, uuid: BluetoothUUID(short: UInt16(token)), properties: 0x02)
    }

    private func descriptor(_ token: Int) -> Chain.DescriptorInfo { .init(token: token, uuid: BluetoothUUID(short: 0x2901)) }

    private func next(_ outcome: Chain.Outcome) -> Chain.Step? {
        if case .next(let step) = outcome { return step }
        return nil
    }

    private func isUnsolicited(_ outcome: Chain.Outcome) -> Bool {
        if case .unsolicited = outcome { return true }
        return false
    }

    private func finished(_ outcome: Chain.Outcome) -> Tree? {
        if case .finished(let tree) = outcome { return tree }
        return nil
    }

    @Test func aChainWalksServicesThenIncludesCharacteristicsAndDescriptorsAndReachesASecondaryServiceByItsInclude() throws {
        var chain = Chain(peerName: "Peer")
        #expect(chain.start() == .discoverServices)
        // Two primary services; the first includes a service the peripheral did not list, and the second one of the two.
        #expect(next(chain.servicesDiscovered([service(1), service(2)], total: 2, error: nil)) == .discoverIncludedServices(1))
        #expect(next(chain.includedServicesDiscovered(for: 1, [service(3), service(2)], total: 2, error: nil)) == .discoverCharacteristics(1))
        #expect(next(chain.characteristicsDiscovered(for: 1, [characteristic(10), characteristic(11)], total: 2, error: nil)) == .discoverDescriptors(10))
        #expect(next(chain.descriptorsDiscovered(for: 10, [descriptor(100)], total: 1, error: nil)) == .discoverDescriptors(11))
        #expect(next(chain.descriptorsDiscovered(for: 11, [], total: 0, error: nil)) == .discoverIncludedServices(2))
        #expect(next(chain.includedServicesDiscovered(for: 2, [], total: 0, error: nil)) == .discoverCharacteristics(2))
        #expect(next(chain.characteristicsDiscovered(for: 2, [], total: 0, error: nil)) == .discoverIncludedServices(3))
        #expect(next(chain.includedServicesDiscovered(for: 3, [], total: 0, error: nil)) == .discoverCharacteristics(3))
        #expect(next(chain.characteristicsDiscovered(for: 3, [characteristic(30)], total: 1, error: nil)) == .discoverDescriptors(30))
        let built = try #require(finished(chain.descriptorsDiscovered(for: 30, [], total: 0, error: nil)))
        // The secondary service was reached only through the include, and is not primary.
        #expect(built.services.map(\.token) == [1, 2, 3])
        #expect(built.services.map(\.primary) == [true, true, false])
        #expect(built.services[0].includes == [2, 1])
        #expect(built.services[0].characteristics.map(\.token) == [10, 11])
        #expect(built.services[0].characteristics[0].descriptors.map(\.token) == [100])
        #expect(built.services[2].characteristics.map(\.token) == [30])
        #expect(built.peerName == "Peer")
        #expect(!chain.isRunning)
        #expect(chain.counters.chainsFinished == 1)
    }

    @Test func seventyServicesTakeSixtyFourAndCountSix() throws {
        var chain = Chain(peerName: nil)
        _ = chain.start()
        var outcome = chain.servicesDiscovered((1...64).map { service($0) }, total: 70, error: nil)
        for token in 1...64 {
            #expect(next(outcome) == .discoverIncludedServices(token))
            outcome = chain.includedServicesDiscovered(for: token, [], total: 0, error: nil)
            #expect(next(outcome) == .discoverCharacteristics(token))
            outcome = chain.characteristicsDiscovered(for: token, [], total: 0, error: nil)
        }
        let built = try #require(finished(outcome))
        #expect(built.services.count == BluetoothLimits.tableServices)
        #expect(chain.counters.servicesOmitted == 6)
        // A service that would be appended past the bound is left out of the includes, and counted.
        var full = Chain(peerName: nil)
        _ = full.start()
        _ = full.servicesDiscovered((1...64).map { service($0) }, total: 64, error: nil)
        _ = full.includedServicesDiscovered(for: 1, [service(1), service(200)], total: 2, error: nil)
        #expect(full.counters.includesOmitted == 1)
    }

    @Test func characteristicsBeyondWhatTheTableHasRoomForAreLeftOutAndCounted() {
        var chain = Chain(peerName: nil)
        _ = chain.start()
        _ = chain.servicesDiscovered([service(1)], total: 1, error: nil)
        _ = chain.includedServicesDiscovered(for: 1, [], total: 0, error: nil)
        let wanted = BluetoothLimits.attributeHandles
        _ = chain.characteristicsDiscovered(for: 1, (1...(wanted / 2)).map(characteristic), total: wanted, error: nil)
        #expect(chain.counters.characteristicsOmitted == wanted - wanted / 2)
    }

    @Test func aCharacteristicsDescriptorsAreCutAtEight() throws {
        var chain = Chain(peerName: nil)
        _ = chain.start()
        _ = chain.servicesDiscovered([service(1)], total: 1, error: nil)
        _ = chain.includedServicesDiscovered(for: 1, [], total: 0, error: nil)
        _ = chain.characteristicsDiscovered(for: 1, [characteristic(10)], total: 1, error: nil)
        let built = try #require(finished(chain.descriptorsDiscovered(for: 10, (1...12).map { descriptor($0) }, total: 12, error: nil)))
        #expect(built.services[0].characteristics[0].descriptors.count == BluetoothLimits.descriptorsPerCharacteristic)
        #expect(chain.counters.descriptorsOmitted == 4)
    }

    @Test func aCallbackTheChainDoesNotWaitForIsIgnoredAndCounted() {
        var chain = Chain(peerName: nil)
        // Before it started, and after it ended.
        #expect(next(chain.characteristicsDiscovered(for: 1, [], total: 0, error: nil)) == nil)
        _ = chain.start()
        _ = chain.servicesDiscovered([service(1)], total: 1, error: nil)
        // A second didDiscoverServices while the chain waits for the included services.
        let duplicate = chain.servicesDiscovered([service(1), service(2)], total: 2, error: nil)
        #expect(isUnsolicited(duplicate), "a second answer to the services call was taken")
        // The late answers of a chain that was abandoned (another service, another kind of call).
        #expect(isUnsolicited(chain.characteristicsDiscovered(for: 1, [characteristic(10)], total: 1, error: nil)), "a late answer was taken")
        #expect(isUnsolicited(chain.includedServicesDiscovered(for: 7, [], total: 0, error: nil)), "an answer for another service was taken")
        #expect(chain.counters.unsolicited == 4)
        // The chain goes on with the answer it waits for.
        #expect(next(chain.includedServicesDiscovered(for: 1, [], total: 0, error: nil)) == .discoverCharacteristics(1))
    }

    @Test func anErrorAtAnyStepFailsTheChainWithItsError() {
        func chain(upTo step: Int) -> Chain {
            var chain = Chain(peerName: nil)
            _ = chain.start()
            if step >= 1 { _ = chain.servicesDiscovered([service(1)], total: 1, error: nil) }
            if step >= 2 { _ = chain.includedServicesDiscovered(for: 1, [], total: 0, error: nil) }
            if step >= 3 { _ = chain.characteristicsDiscovered(for: 1, [characteristic(10)], total: 1, error: nil) }
            return chain
        }
        func failed(_ outcome: Chain.Outcome) -> RadioError? {
            if case .failed(let error) = outcome { return error }
            return nil
        }
        var one = chain(upTo: 0)
        #expect(failed(one.servicesDiscovered([], total: 0, error: .att(0x0e))) == .att(0x0e))
        var two = chain(upTo: 1)
        #expect(failed(two.includedServicesDiscovered(for: 1, [], total: 0, error: .connectionTimeout)) == .connectionTimeout)
        var three = chain(upTo: 2)
        #expect(failed(three.characteristicsDiscovered(for: 1, [], total: 0, error: .peripheralDisconnected)) == .peripheralDisconnected)
        var four = chain(upTo: 3)
        #expect(failed(four.descriptorsDiscovered(for: 10, [], total: 0, error: .other)) == .other)
        // Nothing more is taken after it.
        #expect(isUnsolicited(four.descriptorsDiscovered(for: 10, [], total: 0, error: nil)), "a callback after the failure was taken")
        #expect(!four.isRunning)
        #expect(four.counters.chainsFailed == 1)
    }

    @Test func aPeerNameIsCutAtTheBoundOnACharacterBoundary() {
        let bound = BluetoothLimits.deviceNameBytes
        #expect(Chain.cut(nil) == nil)
        #expect(Chain.cut(String(repeating: "a", count: bound)) == String(repeating: "a", count: bound))
        #expect(Chain.cut(String(repeating: "a", count: bound + 10)) == String(repeating: "a", count: bound))
        // A two-byte character that would end past the bound goes whole.
        let cut = Chain.cut(String(repeating: "a", count: bound - 1) + "é" + "b")
        #expect(cut == String(repeating: "a", count: bound - 1))
        // A four-byte character and a flag (two scalars) are never split.
        #expect(Chain.cut(String(repeating: "a", count: bound - 3) + "😀")?.utf8.count == bound - 3)
        #expect(Chain.cut(String(repeating: "a", count: bound - 8) + "🇨🇭🇨🇭")?.utf8.count == bound)
        #expect(Chain.cut(String(repeating: "a", count: bound - 6) + "🇨🇭🇨🇭")?.utf8.count == bound - 6)
    }
}

extension RadioAttributes.Admission {
    fileprivate var tokenValue: Token? {
        if case .issue(let token) = self { return token }
        return nil
    }

    fileprivate var isRefusal: Bool {
        if case .refuse = self { return true }
        return false
    }
}
