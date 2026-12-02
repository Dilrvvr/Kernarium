// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

// A radio with no hardware: virtual peripherals behind the bridge's radio
// seam, for the package's tests and the test-only `andarium-bluetooth-probe`,
// never for the application. Everything it says is delivered by `run`, never
// from inside a call of the bridge (the contract of the seam), at a time the
// test's own clock gives, so a run is repeatable.

/// A virtual peripheral: what it advertises, its attributes and how it behaves.
public final class ScriptedPeripheral {
    public struct Descriptor {
        public var uuid: BluetoothUUID
        public var value: [UInt8]

        public init(uuid: BluetoothUUID, value: [UInt8] = []) {
            self.uuid = uuid
            self.value = value
        }
    }

    public struct Characteristic {
        public var uuid: BluetoothUUID
        public var properties: UInt8
        public var value: [UInt8]
        public var descriptors: [Descriptor]
        /// The ATT error a read or a write gets (an encrypted characteristic: 0x05).
        public var accessError: UInt8?

        public init(
            uuid: BluetoothUUID, properties: UInt8, value: [UInt8] = [], descriptors: [Descriptor] = [], accessError: UInt8? = nil
        ) {
            self.uuid = uuid
            self.properties = properties
            self.value = value
            self.descriptors = descriptors
            self.accessError = accessError
        }
    }

    public struct Service {
        public var uuid: BluetoothUUID
        public var primary: Bool
        public var includes: [Int]
        public var characteristics: [Characteristic]

        public init(uuid: BluetoothUUID, primary: Bool = true, includes: [Int] = [], characteristics: [Characteristic] = []) {
            self.uuid = uuid
            self.primary = primary
            self.includes = includes
            self.characteristics = characteristics
        }
    }

    /// A value the peripheral notifies every `interval` nanoseconds while the guest has subscribed.
    public struct Stream {
        public var service: Int
        public var characteristic: Int
        public var interval: UInt64
        public var next: UInt64 = 0
        public var counter: UInt8 = 0

        public init(service: Int, characteristic: Int, interval: UInt64) {
            self.service = service
            self.characteristic = characteristic
            self.interval = interval
        }
    }

    public let key: PeerKey
    public var name: String?
    public var rssi: Int8 = -50
    public var connectable = true
    public var localName: String?
    public var manufacturerData: [UInt8]?
    public var serviceData: [Advertisement.ServiceData] = []
    public var serviceUUIDs: [BluetoothUUID] = []
    public var txPower: Int8?
    /// Whether the peripheral is in range: it advertises and can be connected.
    public var present = true
    public var services: [Service]
    public var streams: [Stream] = []
    /// How many writes without response the radio takes before it asks the sender to wait.
    public var writeBurst = Int.max
    public var maximumWriteWithoutResponse = 512
    public var maximumWriteWithResponse = 512
    /// The latest writes `received` is sure to keep: it keeps at most twice as many.
    public static let historyLimit = 1024
    /// Writes the peripheral received, in order (characteristic position, value, with response).
    public private(set) var received: [(service: Int, characteristic: Int, value: [UInt8], withResponse: Bool)] = []

    var connected = false
    var generation: UInt32 = 0
    var window = 0

    public init(key: PeerKey, name: String? = nil, services: [Service] = []) {
        self.key = key
        self.name = name
        self.services = services
    }

    func record(_ location: ScriptedRadio.Location, _ value: [UInt8], withResponse: Bool) {
        received.append((location.service, location.characteristic, value, withResponse))
        // A test that sends a great many writes does not make the history grow without bound.
        if received.count > 2 * ScriptedPeripheral.historyLimit {
            received.removeFirst(received.count - ScriptedPeripheral.historyLimit)
        }
    }

    var advertisement: Advertisement {
        Advertisement(
            peer: key, rssi: rssi, connectable: connectable, localName: localName, manufacturerData: manufacturerData,
            serviceData: serviceData, serviceUUIDs: serviceUUIDs, txPower: txPower)
    }

    // MARK: The peripherals of the guest tests

    /// A peripheral that notifies a heart rate measurement every 100 ms.
    public static func heartRate(key: PeerKey, name: String = "Heart") -> ScriptedPeripheral {
        let measurement = Characteristic(
            uuid: BluetoothUUID(short: 0x2a37), properties: 0x10, value: [0x00, 60],
            descriptors: [Descriptor(uuid: BluetoothUUID(short: 0x2902))])
        let peripheral = ScriptedPeripheral(
            key: key, name: name, services: [Service(uuid: BluetoothUUID(short: 0x180d), characteristics: [measurement])])
        peripheral.localName = name
        peripheral.serviceUUIDs = [BluetoothUUID(short: 0x180d)]
        peripheral.streams = [Stream(service: 0, characteristic: 0, interval: 100 * BluetoothLimits.nanosecondsPerMillisecond)]
        return peripheral
    }

    /// A peripheral with a long readable value, a writable value, a value that takes writes without
    /// response a burst at a time, an indicating value, a described value and an encrypted value.
    public static func box(key: PeerKey, name: String = "Box") -> ScriptedPeripheral {
        let service = BluetoothUUID(bytes16: [0x6b, 0x6f, 0x78, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb])
        func custom(_ number: UInt8) -> BluetoothUUID {
            BluetoothUUID(bytes16: [0x6b, 0x6f, 0x78, number, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb])
        }
        let characteristics = [
            Characteristic(uuid: custom(1), properties: 0x02, value: (0..<300).map { UInt8($0 & 0xff) }),
            Characteristic(uuid: custom(2), properties: 0x0a, value: [1, 2, 3]),
            Characteristic(uuid: custom(3), properties: 0x04),
            Characteristic(
                uuid: custom(4), properties: 0x22, value: [9],
                descriptors: [Descriptor(uuid: BluetoothUUID(short: 0x2902))]),
            Characteristic(
                uuid: custom(5), properties: 0x02, value: [7],
                descriptors: [Descriptor(uuid: BluetoothUUID(short: 0x2901), value: Array("Label".utf8))]),
            Characteristic(uuid: custom(6), properties: 0x0a, value: [5], accessError: 0x05),
        ]
        let peripheral = ScriptedPeripheral(key: key, name: name, services: [Service(uuid: service, characteristics: characteristics)])
        peripheral.localName = name
        peripheral.serviceUUIDs = [service]
        peripheral.writeBurst = 8
        return peripheral
    }

    /// A peripheral that cannot be connected, with service data and manufacturer data.
    public static func beacon(key: PeerKey, name: String = "Beacon") -> ScriptedPeripheral {
        let peripheral = ScriptedPeripheral(key: key, name: name)
        peripheral.connectable = false
        peripheral.localName = name
        peripheral.serviceData = [Advertisement.ServiceData(uuid: BluetoothUUID(short: 0xfeaa), data: [0x10, 0x00, 0x01])]
        peripheral.manufacturerData = [0xff, 0xff, 0x01, 0x02, 0x03]
        peripheral.txPower = -12
        return peripheral
    }
}

/// The radio of a room of `ScriptedPeripheral`s.
public final class ScriptedRadio: BluetoothRadio {
    public enum Call: Equatable {
        case scanning(Bool, allowDuplicates: Bool)
        case connect(PeerKey)
        case cancelConnect(PeerKey)
        case disconnect(PeerKey)
        case discover(PeerKey)
        case read(PeerKey, AttributeID)
        case write(PeerKey, AttributeID, [UInt8], withResponse: Bool)
        case setNotify(PeerKey, AttributeID, Bool)
        case readRSSI(PeerKey)
    }

    /// A call that carries a radio operation, with the operation (the calls keep their shorter form).
    public struct Issued: Equatable {
        public enum Kind: Equatable { case connect, cancelConnect, disconnect, discover }
        public var kind: Kind
        public var peer: PeerKey
        public var operation: RadioOperation

        public init(kind: Kind, peer: PeerKey, operation: RadioOperation) {
            self.kind = kind
            self.peer = peer
            self.operation = operation
        }
    }

    struct Location: Equatable {
        var service: Int
        var characteristic: Int
        /// The descriptor's position, or nil for the characteristic itself.
        var descriptor: Int?
    }

    /// The latest operations kept for a peer of each kind: at most twice as many are held.
    public static let historyLimit = 1024

    public weak var events: (any BluetoothRadioEvents)?
    public private(set) var calls: [Call] = []
    /// The calls that carry an operation, in order.
    public private(set) var issued: [Issued] = []
    public var peripherals: [PeerKey: ScriptedPeripheral] = [:]
    /// What each kind of answer waits, in nanoseconds.
    public var latency: UInt64 = 0
    /// Peers the radio never answers a connect of.
    public var silent: Set<PeerKey> = []
    /// Peers whose connect fails, with the error.
    public var failing: [PeerKey: RadioError] = [:]
    /// The error a request to start notifications is answered with (the subscription is not made).
    public var notifyFailure: RadioError?
    /// Whether answers are delivered from inside the call that asked for them (a radio that breaks the
    /// seam's contract the way a real one might, by accident), instead of from `run`.
    public var deliverInline = false
    /// The advertisement interval of a present peripheral while the radio scans.
    public var advertisingInterval: UInt64 = 100 * BluetoothLimits.nanosecondsPerMillisecond
    /// What the radio reports once the bridge says `radioNeeded`, and never before: a radio that creates its central
    /// manager only when the guest uses Bluetooth. Nil is a radio that reports on its own, as a test's rig does.
    public var powerOnNeed: RadioPower?
    /// How many times the bridge said the radio is needed.
    public private(set) var neededCount = 0
    /// Called at the start of every `maximumWriteLength` query, for a test that makes the radio talk from inside one.
    public var onMaximumWriteLength: ((PeerKey) -> Void)?
    public private(set) var scanning = false
    public private(set) var allowingDuplicates = false

    private let clock: () -> UInt64
    private var queue: [(due: UInt64, order: Int, tag: RadioOperation?, action: () -> Void)] = []
    /// Per peer: the connect operations asked, those that have not ended (answered with a failure, ended by a
    /// disconnect or cancelled), the one whose connection stands, and the discoveries asked.
    private var connectOperations: [PeerKey: [RadioOperation]] = [:]
    private var openConnects: [PeerKey: Set<RadioOperation>] = [:]
    private var liveConnect: [PeerKey: RadioOperation] = [:]
    private var discoveryOperations: [PeerKey: [RadioOperation]] = [:]
    private var order = 0
    private var nextAdvertisement: [PeerKey: UInt64] = [:]
    private var locations: [PeerKey: [AttributeID: Location]] = [:]
    private var nextID: UInt32 = 1
    private var notifying: [PeerKey: Set<AttributeID>] = [:]

    public init(clock: @escaping () -> UInt64) {
        self.clock = clock
    }

    /// A test that asks for a great many operations does not make a history grow without bound, whatever it clears.
    private static func trim(_ history: inout [RadioOperation]?) {
        guard let count = history?.count, count > 2 * historyLimit else { return }
        history?.removeFirst(count - historyLimit)
    }

    public func clearCalls() {
        calls.removeAll()
        issued.removeAll()
    }

    public func add(_ peripheral: ScriptedPeripheral) { peripherals[peripheral.key] = peripheral }

    // MARK: Time

    /// The operations the bridge asked (a discovery, a read, a write with response, a change of notifications) whose
    /// answer has not been given, and the most there ever were: what a link has out at the radio.
    public private(set) var operationsOut = 0
    public private(set) var peakOperationsOut = 0

    private func scheduleOperation(_ action: @escaping () -> Void) {
        operationsOut += 1
        peakOperationsOut = max(peakOperationsOut, operationsOut)
        schedule { [self] in
            operationsOut -= 1
            action()
        }
    }

    private func schedule(after delay: UInt64? = nil, tag: RadioOperation? = nil, _ action: @escaping () -> Void) {
        if deliverInline { return action() }
        order += 1
        queue.append((clock() &+ (delay ?? latency), order, tag, action))
    }

    /// Says what is due at `now` (the clock the radio was made with): answers, the peripherals'
    /// advertisements while the radio scans and their notifications. Nothing is said from inside a call.
    public func run() {
        let now = clock()
        advertise(now: now)
        stream(now: now)
        while let index = queue.indices.filter({ queue[$0].due <= now }).min(by: { (queue[$0].due, queue[$0].order) < (queue[$1].due, queue[$1].order) }) {
            let item = queue.remove(at: index)
            item.action()
        }
    }

    public var nextDeadline: UInt64? {
        var due = queue.map(\.due)
        if scanning { due += peripherals.values.filter(\.present).map { nextAdvertisement[$0.key] ?? clock() } }
        for peripheral in peripherals.values where peripheral.connected {
            for stream in peripheral.streams where isNotifying(peripheral.key, stream) { due.append(stream.next) }
        }
        return due.min()
    }

    private func advertise(now: UInt64) {
        guard scanning else { return }
        for peripheral in peripherals.values.sorted(by: { $0.key.bytes.lexicographicallyPrecedes($1.key.bytes) }) where peripheral.present {
            if let due = nextAdvertisement[peripheral.key], due > now { continue }
            nextAdvertisement[peripheral.key] = now &+ advertisingInterval
            events?.radioAdvertisement(peripheral.advertisement)
        }
    }

    /// Delivers one advertisement of a peripheral now, whether or not the radio scans (a test's own pace).
    public func advertise(_ key: PeerKey) {
        guard let peripheral = peripherals[key] else { return }
        events?.radioAdvertisement(peripheral.advertisement)
    }

    private func isNotifying(_ key: PeerKey, _ stream: ScriptedPeripheral.Stream) -> Bool {
        guard let id = locations[key]?.first(where: { $0.value == Location(service: stream.service, characteristic: stream.characteristic) })?.key
        else { return false }
        return notifying[key]?.contains(id) ?? false
    }

    private func stream(now: UInt64) {
        for peripheral in peripherals.values.sorted(by: { $0.key.bytes.lexicographicallyPrecedes($1.key.bytes) }) where peripheral.connected {
            for index in peripheral.streams.indices {
                var stream = peripheral.streams[index]
                guard isNotifying(peripheral.key, stream), let id = identifier(peripheral.key, stream) else { continue }
                if stream.next == 0 { stream.next = now }
                while stream.next <= now {
                    stream.counter &+= 1
                    stream.next &+= stream.interval
                    var value = peripheral.services[stream.service].characteristics[stream.characteristic].value
                    if !value.isEmpty { value[value.count - 1] = stream.counter }
                    peripheral.services[stream.service].characteristics[stream.characteristic].value = value
                    events?.radioValue(peripheral.key, id, .success(value))
                }
                peripheral.streams[index] = stream
            }
        }
    }

    private func identifier(_ key: PeerKey, _ stream: ScriptedPeripheral.Stream) -> AttributeID? {
        locations[key]?.first { $0.value == Location(service: stream.service, characteristic: stream.characteristic) }?.key
    }

    // MARK: What a test does to the room

    /// The peripheral sends a value, as a notification or an indication.
    public func notify(_ key: PeerKey, service: Int, characteristic: Int, value: [UInt8]) {
        guard let id = locations[key]?.first(where: { $0.value == Location(service: service, characteristic: characteristic) })?.key
        else { return }
        peripherals[key]?.services[service].characteristics[characteristic].value = value
        events?.radioValue(key, id, .success(value))
    }

    /// The services of a connected peripheral changed: it is told to the bridge.
    public func changeDatabase(_ key: PeerKey, _ change: (inout [ScriptedPeripheral.Service]) -> Void) {
        guard let peripheral = peripherals[key] else { return }
        change(&peripheral.services)
        peripheral.generation += 1
        locations[key] = nil
        notifying[key] = nil
        events?.radioServicesChanged(key)
    }

    /// The peripheral goes away: a link to it ends with `error`, under the operation of the connect that made it.
    public func lose(_ key: PeerKey, error: RadioError = .connectionTimeout) {
        guard let peripheral = peripherals[key] else { return }
        peripheral.present = false
        guard peripheral.connected else { return }
        peripheral.connected = false
        notifying[key] = nil
        let operation = liveConnect.removeValue(forKey: key) ?? lastConnectOperation(key) ?? RadioOperation(raw: 0)
        openConnects[key]?.remove(operation)
        events?.radioDisconnected(key, operation, error)
    }

    /// The radio answers a connect it had left unanswered (the latest connect asked, unless `operation` says another).
    public func answerConnect(_ key: PeerKey, success: Bool, error: RadioError = .connectionFailed, operation: RadioOperation? = nil) {
        let operation = operation ?? lastConnectOperation(key) ?? RadioOperation(raw: 0)
        if success {
            peripherals[key]?.connected = true
            liveConnect[key] = operation
            events?.radioConnected(key, operation)
        } else {
            openConnects[key]?.remove(operation)
            events?.radioConnectFailed(key, operation, error)
        }
    }

    // MARK: Any event under any operation

    /// The operations asked of the radio for a peer, in order, and the latest of each kind.
    public func connectOperations(_ key: PeerKey) -> [RadioOperation] { connectOperations[key] ?? [] }
    public func lastConnectOperation(_ key: PeerKey) -> RadioOperation? { connectOperations[key]?.last }
    public func lastDiscoveryOperation(_ key: PeerKey) -> RadioOperation? { discoveryOperations[key]?.last }
    public func discoveryOperationCount(_ key: PeerKey) -> Int { discoveryOperations[key]?.count ?? 0 }

    /// Says a connect result, a disconnect or a discovery result under an operation of the test's choosing: the latest
    /// asked for the peer when none is named, any number at all (one that ended, or was never given) when it is.
    public func deliverConnected(_ key: PeerKey, operation: RadioOperation? = nil) {
        events?.radioConnected(key, operation ?? lastConnectOperation(key) ?? RadioOperation(raw: 0))
    }

    public func deliverConnectFailed(_ key: PeerKey, _ error: RadioError = .connectionFailed, operation: RadioOperation? = nil) {
        events?.radioConnectFailed(key, operation ?? lastConnectOperation(key) ?? RadioOperation(raw: 0), error)
    }

    public func deliverDisconnected(_ key: PeerKey, _ error: RadioError? = nil, operation: RadioOperation? = nil) {
        events?.radioDisconnected(key, operation ?? lastConnectOperation(key) ?? RadioOperation(raw: 0), error)
    }

    public func deliverDiscovered(
        _ key: PeerKey, _ result: Result<AttributeTree, RadioError>, operation: RadioOperation? = nil
    ) {
        events?.radioDiscovered(key, operation ?? lastDiscoveryOperation(key) ?? RadioOperation(raw: 0), result)
    }

    // MARK: BluetoothRadio

    public func radioNeeded() {
        neededCount += 1
        guard let power = powerOnNeed else { return }
        schedule { [self] in events?.radioPower(power) }
    }

    public func setScanning(_ on: Bool, allowDuplicates: Bool) {
        calls.append(.scanning(on, allowDuplicates: allowDuplicates))
        scanning = on
        allowingDuplicates = allowDuplicates
        if !on { nextAdvertisement.removeAll() }
    }

    public func connect(_ peer: PeerKey, _ operation: RadioOperation) {
        calls.append(.connect(peer))
        issued.append(Issued(kind: .connect, peer: peer, operation: operation))
        connectOperations[peer, default: []].append(operation)
        ScriptedRadio.trim(&connectOperations[peer])
        openConnects[peer, default: []].insert(operation)
        guard !silent.contains(peer) else { return }
        schedule(tag: operation) { [self] in
            guard openConnects[peer]?.contains(operation) == true else { return }
            if let error = failing[peer] {
                openConnects[peer]?.remove(operation)
                events?.radioConnectFailed(peer, operation, error)
            } else if let peripheral = peripherals[peer], peripheral.present, peripheral.connectable {
                peripheral.connected = true
                liveConnect[peer] = operation
                events?.radioConnected(peer, operation)
            } else {
                openConnects[peer]?.remove(operation)
                events?.radioConnectFailed(peer, operation, .connectionFailed)
            }
        }
    }

    /// A connect that has not completed ends with a failure under its own operation (Core Bluetooth cancels with
    /// an error), and what it still had to say is not said; one that completed is not cancelled by this.
    public func cancelConnect(_ peer: PeerKey, _ operation: RadioOperation) {
        calls.append(.cancelConnect(peer))
        issued.append(Issued(kind: .cancelConnect, peer: peer, operation: operation))
        guard liveConnect[peer] != operation, openConnects[peer]?.contains(operation) == true else { return }
        queue.removeAll { $0.tag == operation }
        openConnects[peer]?.remove(operation)
        guard !silent.contains(peer) else { return }
        schedule { [self] in events?.radioConnectFailed(peer, operation, .connectionFailed) }
    }

    /// Ends the connection `operation` made, if it stands, and tells the end under that operation unless the operation
    /// had ended already (a radio names no operation after its end).
    public func disconnect(_ peer: PeerKey, _ operation: RadioOperation) {
        calls.append(.disconnect(peer))
        issued.append(Issued(kind: .disconnect, peer: peer, operation: operation))
        if liveConnect[peer] == operation {
            peripherals[peer]?.connected = false
            notifying[peer] = nil
            liveConnect[peer] = nil
        }
        guard openConnects[peer]?.contains(operation) == true else { return }
        openConnects[peer]?.remove(operation)
        schedule { [self] in events?.radioDisconnected(peer, operation, nil) }
    }

    public func discover(_ peer: PeerKey, _ operation: RadioOperation) {
        calls.append(.discover(peer))
        issued.append(Issued(kind: .discover, peer: peer, operation: operation))
        discoveryOperations[peer, default: []].append(operation)
        ScriptedRadio.trim(&discoveryOperations[peer])
        guard let peripheral = peripherals[peer], peripheral.connected else {
            return scheduleOperation { [self] in events?.radioDiscovered(peer, operation, .failure(.peripheralDisconnected)) }
        }
        var map: [AttributeID: Location] = [:]
        var services: [AttributeTree.Service] = []
        for (serviceIndex, service) in peripheral.services.enumerated() {
            var characteristics: [AttributeTree.Characteristic] = []
            for (characteristicIndex, characteristic) in service.characteristics.enumerated() {
                let id = AttributeID(raw: nextID)
                nextID += 1
                map[id] = Location(service: serviceIndex, characteristic: characteristicIndex)
                var descriptors: [AttributeTree.Descriptor] = []
                for (descriptorIndex, descriptor) in characteristic.descriptors.enumerated() {
                    let descriptorID = AttributeID(raw: nextID)
                    nextID += 1
                    map[descriptorID] = Location(service: serviceIndex, characteristic: characteristicIndex, descriptor: descriptorIndex)
                    descriptors.append(AttributeTree.Descriptor(id: descriptorID, uuid: descriptor.uuid))
                }
                characteristics.append(
                    AttributeTree.Characteristic(id: id, uuid: characteristic.uuid, properties: characteristic.properties, descriptors: descriptors))
            }
            services.append(
                AttributeTree.Service(uuid: service.uuid, primary: service.primary, includes: service.includes, characteristics: characteristics))
        }
        locations[peer] = map
        let tree = AttributeTree(peerName: peripheral.name, services: services)
        scheduleOperation { [self] in events?.radioDiscovered(peer, operation, .success(tree)) }
    }

    public func read(_ peer: PeerKey, _ attribute: AttributeID) {
        calls.append(.read(peer, attribute))
        guard let peripheral = peripherals[peer], let location = locations[peer]?[attribute] else {
            return scheduleOperation { [self] in events?.radioValue(peer, attribute, .failure(.other)) }
        }
        let characteristic = peripheral.services[location.service].characteristics[location.characteristic]
        let result: Result<[UInt8], RadioError>
        if let error = characteristic.accessError {
            result = .failure(.att(error))
        } else if let descriptor = location.descriptor {
            result = .success(characteristic.descriptors[descriptor].value)
        } else {
            result = .success(characteristic.value)
        }
        scheduleOperation { [self] in events?.radioValue(peer, attribute, result) }
    }

    public func write(_ peer: PeerKey, _ attribute: AttributeID, _ value: [UInt8], withResponse: Bool) {
        calls.append(.write(peer, attribute, value, withResponse: withResponse))
        guard let peripheral = peripherals[peer], let location = locations[peer]?[attribute] else {
            if withResponse { scheduleOperation { [self] in events?.radioWrote(peer, attribute, .other) } }
            return
        }
        let characteristic = peripheral.services[location.service].characteristics[location.characteristic]
        if !withResponse {
            peripheral.window += 1
            peripheral.record(location, value, withResponse: false)
            peripheral.services[location.service].characteristics[location.characteristic].value = value
            if peripheral.window >= peripheral.writeBurst {
                schedule(after: 20 * BluetoothLimits.nanosecondsPerMillisecond) { [self] in
                    peripheral.window = 0
                    events?.radioReadyToWriteWithoutResponse(peer)
                }
            }
            return
        }
        let error: RadioError? = characteristic.accessError.map { .att($0) }
        if error == nil {
            peripheral.record(location, value, withResponse: true)
            if let descriptor = location.descriptor {
                peripheral.services[location.service].characteristics[location.characteristic].descriptors[descriptor].value = value
            } else {
                peripheral.services[location.service].characteristics[location.characteristic].value = value
            }
        }
        scheduleOperation { [self] in events?.radioWrote(peer, attribute, error) }
    }

    public func setNotify(_ peer: PeerKey, _ characteristic: AttributeID, _ on: Bool) {
        calls.append(.setNotify(peer, characteristic, on))
        let failure = on ? notifyFailure : nil
        if failure != nil {
            // not subscribed
        } else if on {
            notifying[peer, default: []].insert(characteristic)
        } else {
            notifying[peer]?.remove(characteristic)
        }
        scheduleOperation { [self] in events?.radioNotifyState(peer, characteristic, failure) }
    }

    public func readRSSI(_ peer: PeerKey) {
        calls.append(.readRSSI(peer))
        let rssi = peripherals[peer]?.rssi ?? -127
        schedule { [self] in events?.radioRSSI(peer, rssi) }
    }

    public func canSendWriteWithoutResponse(_ peer: PeerKey) -> Bool {
        guard let peripheral = peripherals[peer] else { return false }
        return peripheral.window < peripheral.writeBurst
    }

    public func maximumWriteLength(_ peer: PeerKey, withResponse: Bool) -> Int {
        // A radio that talks from inside a query (a test sets this to make it say something there).
        onMaximumWriteLength?(peer)
        guard let peripheral = peripherals[peer] else { return 0 }
        return withResponse ? peripheral.maximumWriteWithResponse : peripheral.maximumWriteWithoutResponse
    }
}
