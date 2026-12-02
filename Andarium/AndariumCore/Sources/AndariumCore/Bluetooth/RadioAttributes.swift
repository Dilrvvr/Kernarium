// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a discovery found, over the radio's own tokens for its objects (a characteristic, a descriptor): the shape
/// of `AttributeTree` before the attributes have names (`RadioAttributes.install` gives them).
public struct DiscoveredTree<Token: Hashable> {
    public struct Descriptor {
        public var token: Token
        public var uuid: BluetoothUUID

        public init(token: Token, uuid: BluetoothUUID) {
            self.token = token
            self.uuid = uuid
        }
    }

    public struct Characteristic {
        public var token: Token
        public var uuid: BluetoothUUID
        public var properties: UInt8
        public var descriptors: [Descriptor]

        public init(token: Token, uuid: BluetoothUUID, properties: UInt8, descriptors: [Descriptor] = []) {
            self.token = token
            self.uuid = uuid
            self.properties = properties
            self.descriptors = descriptors
        }
    }

    public struct Service {
        public var token: Token
        public var uuid: BluetoothUUID
        public var primary: Bool
        /// Positions in `DiscoveredTree.services`.
        public var includes: [Int]
        public var characteristics: [Characteristic]

        public init(token: Token, uuid: BluetoothUUID, primary: Bool, includes: [Int] = [], characteristics: [Characteristic] = []) {
            self.token = token
            self.uuid = uuid
            self.primary = primary
            self.includes = includes
            self.characteristics = characteristics
        }
    }

    public var peerName: String?
    public var services: [Service]

    public init(peerName: String? = nil, services: [Service] = []) {
        self.peerName = peerName
        self.services = services
    }
}

/// What the attribute ids did, as numbers.
public struct RadioAttributeCounters: Equatable, Sendable {
    public var idsAssigned = 0
    /// A discovery answered failed because the next id would not fit.
    public var idsExhausted = 0
    /// Operations refused because the link had `radioOperationsPerLink` out.
    public var operationsOverLimit = 0
    /// Calls under an id the radio does not hold, and answers with no operation outstanding for them.
    public var unknownIds = 0
    public var answersUnmatched = 0
    /// Rediscoveries of a link whose services came in the order of the earlier discovery, and in another.
    public var rediscoveriesSameOrder = 0
    public var rediscoveriesOtherOrder = 0
    /// Discoveries that returned the GAP (0x1800), GATT (0x1801) and HID (0x1812) services.
    public var discoveriesWithGap = 0
    public var discoveriesWithGatt = 0
    public var discoveriesWithHid = 0
    /// ATT errors 0x05 and 0x0F of reads, and reads that succeeded after one of them for the same characteristic.
    public var readsRefusedAuthentication = 0
    public var readsRefusedEncryption = 0
    public var readsSucceededAfterRefusal = 0

    public init() {}
}

/// The attribute ids of the radio and the routing of its answers (the pure side of Core Bluetooth's objects, which it
/// holds as `Token`s: the radio keeps a strong reference to each object it has a token for, so a token is never
/// reused for another object while it is mapped).
///
/// - Every characteristic and descriptor of a discovered tree gets a new `AttributeID` from one counter for the
///   radio's life: never reused across rediscoveries, links or peers.
/// - An answer comes under the id its operation was asked by. After a rediscovery the new tree's ids are current, and
///   an old id stays mapped only while an operation asked under it is outstanding.
/// - Core Bluetooth merges a read's result and a notification in one callback: a value answers the oldest outstanding
///   read of its token, else it is a notification under the token's current id.
/// - A link's end drops every outstanding operation without an answer, and a link holds at most
///   `BluetoothLimits.radioOperationsPerLink` of them.
public struct RadioAttributes<Token: Hashable> {
    /// What the radio does with a call: make the Core Bluetooth call for the token, or answer at once (the answer is
    /// posted: an error for the operation's own answer, nil for a notify change that ended nothing).
    public enum Admission {
        case issue(Token)
        case refuse(RadioError?)
    }

    /// What a value of a token is.
    public enum ValueRoute: Equatable {
        case read(AttributeID)
        case notification(AttributeID)
        case unmatched
    }

    /// How a read ended, for the counters.
    public enum ReadOutcome {
        case value
        case attError(UInt8)
        case failed
    }

    private struct Entry {
        var peer: PeerKey
        var token: Token
    }

    private struct Pending {
        var reads: [AttributeID] = []
        var writes: [AttributeID] = []
        var notifies: [AttributeID] = []

        var isEmpty: Bool { reads.isEmpty && writes.isEmpty && notifies.isEmpty }

        func references(_ id: AttributeID) -> Bool {
            reads.contains(id) || writes.contains(id) || notifies.contains(id)
        }
    }

    public private(set) var counters = RadioAttributeCounters()
    private var nextRaw: UInt64
    private var entries: [AttributeID: Entry] = [:]
    private var idsByPeer: [PeerKey: Set<AttributeID>] = [:]
    private var currentID: [Token: AttributeID] = [:]
    private var pending: [Token: Pending] = [:]
    private var outstanding: [PeerKey: Int] = [:]
    private var serviceOrder: [PeerKey: [BluetoothUUID]] = [:]
    /// The tokens whose last read was refused for authentication or encryption (a bounded few).
    private var refused: Set<Token> = []
    private static var refusedKept: Int { 64 }

    public init(firstID: UInt32 = 1) {
        nextRaw = UInt64(max(firstID, 1))
    }

    /// Ids and operations the type holds, for the test that shows it returns to empty.
    public var stateCount: Int { entries.count + currentID.count + pending.count + outstanding.count + serviceOrder.count + refused.count }

    // MARK: A discovery

    /// Gives the attributes of a discovered tree their ids and makes them current for the peer, or fails the discovery
    /// when the ids are used up.
    public mutating func install(_ peer: PeerKey, _ tree: DiscoveredTree<Token>) -> Result<AttributeTree, RadioError> {
        let needed = tree.services.reduce(0) { $0 + $1.characteristics.reduce(0) { $0 + 1 + $1.descriptors.count } }
        guard nextRaw - 1 + UInt64(needed) <= UInt64(UInt32.max) else {
            counters.idsExhausted += 1
            return .failure(.other)
        }
        // What the peer had is no longer current: it stays mapped only while an operation under it is outstanding.
        for id in idsByPeer[peer] ?? [] {
            guard let entry = entries[id] else { continue }
            currentID[entry.token] = nil
            drop(id)
        }
        let order = tree.services.map(\.uuid)
        if let before = serviceOrder[peer] {
            if before == order { counters.rediscoveriesSameOrder += 1 } else { counters.rediscoveriesOtherOrder += 1 }
        }
        serviceOrder[peer] = order
        for uuid in [0x1800, 0x1801, 0x1812] where order.contains(BluetoothUUID(short: UInt16(uuid))) {
            switch uuid {
            case 0x1800: counters.discoveriesWithGap += 1
            case 0x1801: counters.discoveriesWithGatt += 1
            default: counters.discoveriesWithHid += 1
            }
        }
        var services: [AttributeTree.Service] = []
        for service in tree.services {
            var characteristics: [AttributeTree.Characteristic] = []
            for characteristic in service.characteristics {
                let id = assign(peer, characteristic.token)
                let descriptors = characteristic.descriptors.map {
                    AttributeTree.Descriptor(id: assign(peer, $0.token), uuid: $0.uuid)
                }
                characteristics.append(
                    AttributeTree.Characteristic(
                        id: id, uuid: characteristic.uuid, properties: characteristic.properties, descriptors: descriptors))
            }
            services.append(
                AttributeTree.Service(
                    uuid: service.uuid, primary: service.primary, includes: service.includes, characteristics: characteristics))
        }
        return .success(AttributeTree(peerName: tree.peerName, services: services))
    }

    private mutating func assign(_ peer: PeerKey, _ token: Token) -> AttributeID {
        let id = AttributeID(raw: UInt32(nextRaw))
        nextRaw += 1
        counters.idsAssigned += 1
        entries[id] = Entry(peer: peer, token: token)
        idsByPeer[peer, default: []].insert(id)
        currentID[token] = id
        return id
    }

    /// Takes an id out when it is not current and no operation under it is outstanding.
    private mutating func drop(_ id: AttributeID) {
        guard let entry = entries[id], currentID[entry.token] != id, pending[entry.token]?.references(id) != true else { return }
        entries[id] = nil
        idsByPeer[entry.peer]?.remove(id)
        if idsByPeer[entry.peer]?.isEmpty == true { idsByPeer[entry.peer] = nil }
    }

    /// The link ended: every id and every outstanding operation of the peer goes, with no answer.
    public mutating func peerEnded(_ peer: PeerKey) {
        for id in idsByPeer[peer] ?? [] {
            guard let entry = entries[id] else { continue }
            entries[id] = nil
            if currentID[entry.token] == id { currentID[entry.token] = nil }
            pending[entry.token] = nil
            refused.remove(entry.token)
        }
        idsByPeer[peer] = nil
        outstanding[peer] = nil
        serviceOrder[peer] = nil
    }

    // MARK: What the bridge asks

    /// The token of an attribute the radio holds for the peer.
    public func token(_ peer: PeerKey, _ id: AttributeID) -> Token? {
        guard let entry = entries[id], entry.peer == peer else { return nil }
        return entry.token
    }

    public mutating func read(_ peer: PeerKey, _ id: AttributeID) -> Admission {
        admit(peer, id, unknown: .other) { $0.reads.append(id) }
    }

    public mutating func write(_ peer: PeerKey, _ id: AttributeID, withResponse: Bool) -> Admission {
        guard withResponse else {
            guard let token = token(peer, id) else {
                counters.unknownIds += 1
                return .refuse(nil)
            }
            return .issue(token)
        }
        return admit(peer, id, unknown: .other) { $0.writes.append(id) }
    }

    /// A change of notifications. Off under an id the radio no longer holds is answered without an error: there is
    /// nothing left to switch off.
    public mutating func setNotify(_ peer: PeerKey, _ id: AttributeID, _ on: Bool) -> Admission {
        admit(peer, id, unknown: on ? .other : nil) { $0.notifies.append(id) }
    }

    private mutating func admit(
        _ peer: PeerKey, _ id: AttributeID, unknown: RadioError?, _ record: (inout Pending) -> Void
    ) -> Admission {
        guard let token = token(peer, id) else {
            counters.unknownIds += 1
            return .refuse(unknown)
        }
        guard outstanding[peer, default: 0] < BluetoothLimits.radioOperationsPerLink else {
            counters.operationsOverLimit += 1
            return .refuse(.other)
        }
        outstanding[peer, default: 0] += 1
        var entry = pending[token] ?? Pending()
        record(&entry)
        pending[token] = entry
        return .issue(token)
    }

    // MARK: What Core Bluetooth answers

    /// A value of a characteristic or a descriptor: the answer of its oldest outstanding read, else a notification.
    public mutating func valueArrived(_ token: Token, _ outcome: ReadOutcome) -> ValueRoute {
        if var entry = pending[token], !entry.reads.isEmpty {
            let id = entry.reads.removeFirst()
            settle(token, entry, id, readOutcome: outcome)
            return .read(id)
        }
        guard let id = currentID[token] else {
            counters.answersUnmatched += 1
            return .unmatched
        }
        return .notification(id)
    }

    /// The answer to the oldest outstanding write with response of a token.
    public mutating func writeAnswered(_ token: Token) -> AttributeID? {
        guard var entry = pending[token], !entry.writes.isEmpty else {
            counters.answersUnmatched += 1
            return nil
        }
        let id = entry.writes.removeFirst()
        settle(token, entry, id, readOutcome: nil)
        return id
    }

    /// The answer to the oldest outstanding change of notifications of a token.
    public mutating func notifyAnswered(_ token: Token) -> AttributeID? {
        guard var entry = pending[token], !entry.notifies.isEmpty else {
            counters.answersUnmatched += 1
            return nil
        }
        let id = entry.notifies.removeFirst()
        settle(token, entry, id, readOutcome: nil)
        return id
    }

    private mutating func settle(_ token: Token, _ entry: Pending, _ id: AttributeID, readOutcome: ReadOutcome?) {
        pending[token] = entry.isEmpty ? nil : entry
        if let peer = entries[id]?.peer, let count = outstanding[peer] {
            outstanding[peer] = count > 1 ? count - 1 : nil
        }
        drop(id)
        guard let readOutcome else { return }
        switch readOutcome {
        case .attError(let code):
            if code == 0x05 { counters.readsRefusedAuthentication += 1 }
            if code == 0x0f { counters.readsRefusedEncryption += 1 }
            if code == 0x05 || code == 0x0f, refused.count < Self.refusedKept { refused.insert(token) }
        case .value:
            if refused.remove(token) != nil { counters.readsSucceededAfterRefusal += 1 }
        case .failed:
            break
        }
    }
}

extension RadioAttributes.Admission: Equatable where Token: Equatable {}
