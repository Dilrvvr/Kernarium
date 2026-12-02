// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a chain left out or was never asked, as numbers.
public struct DiscoveryChainCounters: Equatable, Sendable {
    /// Services, characteristics, descriptors and included services beyond the bounds of the table.
    public var servicesOmitted = 0
    public var characteristicsOmitted = 0
    public var descriptorsOmitted = 0
    public var includesOmitted = 0
    /// Callbacks the chain did not wait for: a late answer of a chain that was abandoned, a second
    /// `didDiscoverServices`.
    public var unsolicited = 0
    public var chainsFinished = 0
    public var chainsFailed = 0

    public init() {}
}

/// The steps of one discovery of a peripheral at Core Bluetooth, over the radio's tokens for its objects: the
/// services, then for each one its included services, its characteristics, and for each characteristic its
/// descriptors. One call is out at a time, and the chain accepts only the callback it waits for: Core Bluetooth's
/// callbacks carry the object, not the request, so a late answer of an abandoned chain or a second answer to the
/// same call is ignored and counted.
///
/// An included service that is not among the peripheral's services is appended (not primary) and walked the same
/// way; `includes` are positions in the tree. Every list is read only up to its bound, and what is left out is
/// counted: `BluetoothLimits.tableServices` services, `descriptorsPerCharacteristic` descriptors for a characteristic,
/// and as many characteristics in all as the attribute table has room for.
public struct DiscoveryChain<Token: Hashable> {
    public struct ServiceInfo {
        public var token: Token
        public var uuid: BluetoothUUID

        public init(token: Token, uuid: BluetoothUUID) {
            self.token = token
            self.uuid = uuid
        }
    }

    public struct CharacteristicInfo {
        public var token: Token
        public var uuid: BluetoothUUID
        public var properties: UInt8

        public init(token: Token, uuid: BluetoothUUID, properties: UInt8) {
            self.token = token
            self.uuid = uuid
            self.properties = properties
        }
    }

    public struct DescriptorInfo {
        public var token: Token
        public var uuid: BluetoothUUID

        public init(token: Token, uuid: BluetoothUUID) {
            self.token = token
            self.uuid = uuid
        }
    }

    /// The call the radio makes at Core Bluetooth next.
    public enum Step: Hashable {
        case discoverServices
        case discoverIncludedServices(Token)
        case discoverCharacteristics(Token)
        case discoverDescriptors(Token)
    }

    public enum Outcome {
        case next(Step)
        case finished(DiscoveredTree<Token>)
        case failed(RadioError)
        /// The callback was not the one the chain waits for.
        case unsolicited
    }

    private enum Waiting: Equatable {
        case services
        case included(Int)
        case characteristics(Int)
        case descriptors(service: Int, characteristic: Int)
    }

    private enum Stage { case included, characteristics, descriptors }

    /// Characteristics in all: each takes at least two handles of the attribute table.
    private static var characteristicBound: Int { BluetoothLimits.attributeHandles / 2 }

    public private(set) var counters = DiscoveryChainCounters()
    private var peerName: String?
    private var nodes: [DiscoveredTree<Token>.Service] = []
    private var positions: [Token: Int] = [:]
    private var waiting: Waiting?
    private var cursor = 0
    private var stage = Stage.included
    private var characteristicCursor = 0
    private var characteristics = 0

    /// `peerName` is the peripheral's name, cut at `BluetoothLimits.deviceNameBytes` bytes on a character boundary.
    public init(peerName: String?) {
        self.peerName = DiscoveryChain.cut(peerName)
    }

    /// The text, at most `limit` bytes of UTF-8 (a name's `deviceNameBytes` unless the text has another bound, such as
    /// a descriptor's `attributeValue`) and whole characters.
    public static func cut(_ name: String?, limit: Int = BluetoothLimits.deviceNameBytes) -> String? {
        guard let name, name.utf8.count > limit else { return name }
        var kept = ""
        var bytes = 0
        for character in name {
            bytes += String(character).utf8.count
            guard bytes <= limit else { break }
            kept.append(character)
        }
        return kept
    }

    /// Whether the chain waits for a callback.
    public var isRunning: Bool { waiting != nil }

    public mutating func start() -> Step {
        waiting = .services
        return .discoverServices
    }

    // MARK: Core Bluetooth's callbacks

    /// `total` is how many the peripheral listed; `services` are the first of them, at most as many as the table
    /// takes.
    public mutating func servicesDiscovered(_ services: [ServiceInfo], total: Int, error: RadioError?) -> Outcome {
        guard waiting == .services else { return unsolicited() }
        if let error { return fail(error) }
        for service in services.prefix(BluetoothLimits.tableServices) where positions[service.token] == nil {
            positions[service.token] = nodes.count
            nodes.append(.init(token: service.token, uuid: service.uuid, primary: true))
        }
        counters.servicesOmitted += max(0, total - nodes.count)
        return advance()
    }

    public mutating func includedServicesDiscovered(for token: Token, _ services: [ServiceInfo], total: Int, error: RadioError?) -> Outcome {
        guard waiting == .included(cursor), nodes[cursor].token == token else { return unsolicited() }
        if let error { return fail(error) }
        var taken = 0
        for service in services.prefix(BluetoothLimits.tableServices) {
            taken += 1
            var position = positions[service.token]
            if position == nil, nodes.count < BluetoothLimits.tableServices {
                position = nodes.count
                positions[service.token] = nodes.count
                nodes.append(.init(token: service.token, uuid: service.uuid, primary: false))
            }
            guard let position else {
                counters.includesOmitted += 1
                continue
            }
            if !nodes[cursor].includes.contains(position) { nodes[cursor].includes.append(position) }
        }
        counters.includesOmitted += max(0, total - taken)
        return advance()
    }

    public mutating func characteristicsDiscovered(for token: Token, _ list: [CharacteristicInfo], total: Int, error: RadioError?) -> Outcome {
        guard waiting == .characteristics(cursor), nodes[cursor].token == token else { return unsolicited() }
        if let error { return fail(error) }
        let room = max(0, DiscoveryChain.characteristicBound - characteristics)
        let taken = list.prefix(room)
        for item in taken {
            nodes[cursor].characteristics.append(.init(token: item.token, uuid: item.uuid, properties: item.properties))
        }
        characteristics += taken.count
        counters.characteristicsOmitted += max(0, total - taken.count)
        return advance()
    }

    public mutating func descriptorsDiscovered(for token: Token, _ list: [DescriptorInfo], total: Int, error: RadioError?) -> Outcome {
        guard case .descriptors(let service, let characteristic) = waiting, service == cursor,
            nodes[service].characteristics[characteristic].token == token
        else { return unsolicited() }
        if let error { return fail(error) }
        let taken = list.prefix(BluetoothLimits.descriptorsPerCharacteristic)
        nodes[service].characteristics[characteristic].descriptors = taken.map { .init(token: $0.token, uuid: $0.uuid) }
        counters.descriptorsOmitted += max(0, total - taken.count)
        return advance()
    }

    // MARK: The walk

    private mutating func unsolicited() -> Outcome {
        counters.unsolicited += 1
        return .unsolicited
    }

    private mutating func fail(_ error: RadioError) -> Outcome {
        waiting = nil
        counters.chainsFailed += 1
        return .failed(error)
    }

    /// The next call: the included services and the characteristics of the service at the cursor, then the descriptors
    /// of each of its characteristics, then the next service (those appended last).
    private mutating func advance() -> Outcome {
        while cursor < nodes.count {
            switch stage {
            case .included:
                stage = .characteristics
                waiting = .included(cursor)
                return .next(.discoverIncludedServices(nodes[cursor].token))
            case .characteristics:
                stage = .descriptors
                characteristicCursor = 0
                waiting = .characteristics(cursor)
                return .next(.discoverCharacteristics(nodes[cursor].token))
            case .descriptors:
                if characteristicCursor < nodes[cursor].characteristics.count {
                    let characteristic = characteristicCursor
                    characteristicCursor += 1
                    waiting = .descriptors(service: cursor, characteristic: characteristic)
                    return .next(.discoverDescriptors(nodes[cursor].characteristics[characteristic].token))
                }
                cursor += 1
                stage = .included
            }
        }
        waiting = nil
        counters.chainsFinished += 1
        return .finished(DiscoveredTree(peerName: peerName, services: nodes))
    }
}
