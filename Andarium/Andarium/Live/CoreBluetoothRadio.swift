// SPDX-License-Identifier: GPL-2.0-or-later

#if ANDARIUM_BLUETOOTH

import AndariumCore
import CoreBluetooth
import Foundation

/// A Core Bluetooth object the radio holds a reference to for as long as an id or an operation names it: its identity
/// is the object's, so a token is never reused for another object while it is mapped.
nonisolated final class RadioToken: Hashable {
    let object: AnyObject

    init(_ object: AnyObject) { self.object = object }

    static func == (left: RadioToken, right: RadioToken) -> Bool { left.object === right.object }
    func hash(into hasher: inout Hasher) { hasher.combine(ObjectIdentifier(object)) }
}

/// The session's radio: Core Bluetooth behind the bridge's seam (`BluetoothRadio`). Every method and every delegate
/// callback runs on the session's queue. The decisions that Core Bluetooth's callbacks make hard (which operation a
/// callback answers, what holds a connect back, what an id names, where a discovery stands) are made by the pure types
/// of `AndariumCore` (`RadioAttribution`, `RadioAttributes`, `DiscoveryChain`); this class makes the calls they name and
/// maps the values.
///
/// The central manager is made at the first `radioNeeded`, with iOS's power alert on and no state restoration, so a
/// run whose guest never uses Bluetooth has none. A peripheral is connected with no options and never reconnected by
/// iOS. After `releaseRadio` nothing is reported. In the Simulator no manager is ever made.
nonisolated final class CoreBluetoothRadio: NSObject, @unchecked Sendable, BluetoothSessionRadio, CBCentralManagerDelegate,
    CBPeripheralDelegate
{
    /// The bridge side. Everything the radio says goes through the outbox, which says it from a block posted on the
    /// queue, never from inside a callback of Core Bluetooth or a call of the bridge.
    var events: (any BluetoothRadioEvents)? {
        get { outbox.events }
        set { outbox.events = newValue }
    }
    var activity: (() -> Void)? {
        get { outbox.activity }
        set { outbox.activity = newValue }
    }

    private let queue: DispatchQueue
    private let clock: () -> UInt64
    private var manager: CBCentralManager?
    private var released = false
    private var iosPower = RadioPower.unknown
    private let outbox: RadioOutbox
    private var attributes = RadioAttributes<RadioToken>()
    private var chains: [PeerKey: DiscoveryChain<RadioToken>] = [:]
    /// The calls of each peripheral's discoveries that Core Bluetooth has not answered: a chain that was abandoned leaves
    /// its call here, so that its late answer is not taken for the answer of the same call made by the next chain.
    private var ledgers: [PeerKey: DiscoveryLedger<RadioToken>] = [:]
    private var chainCounters = DiscoveryChainCounters()
    private var sightings = PeripheralTable<CBPeripheral>()
    private var writeLengths: [PeerKey: (withResponse: Int, withoutResponse: Int)] = [:]
    private var facts = RadioFacts()

    init(queue: DispatchQueue, clock: @escaping () -> UInt64) {
        self.queue = queue
        self.clock = clock
        outbox = RadioOutbox(attribution: RadioAttribution(clock: clock), post: { queue.async(execute: $0) })
        super.init()
    }

    private func assertOnQueue() { dispatchPrecondition(condition: .onQueue(queue)) }

    /// Whether a central manager exists (for the tests of the Simulator's refusal).
    var hasManager: Bool {
        assertOnQueue()
        return manager != nil
    }

    // MARK: BluetoothSessionRadio

    var nextDeadline: UInt64? {
        assertOnQueue()
        return released ? nil : outbox.attribution.nextDeadline
    }

    func tick() {
        assertOnQueue()
        guard !released else { return }
        perform(outbox.attribution.tick())
        outbox.schedule()
    }

    var statistics: RadioStatistics {
        assertOnQueue()
        var statistics = RadioStatistics()
        statistics.power = iosPower
        statistics.facts = facts
        statistics.attribution = outbox.attribution.counters
        statistics.attributes = attributes.counters
        var chains = chainCounters
        for chain in self.chains.values { chains.add(chain.counters) }
        statistics.chains = chains
        return statistics
    }

    /// Stops the scan, ends every connection and pending connect the radio made, drops its delegates and its
    /// manager. Nothing is reported after it.
    func releaseRadio() {
        assertOnQueue()
        guard !released else { return }
        released = true
        outbox.release()
        if let manager {
            manager.stopScan()
            for peripheral in sightings.objects where peripheral.state != .disconnected {
                manager.cancelPeripheralConnection(peripheral)
            }
            manager.delegate = nil
        }
        for given in sightings.removeAll() { given.object.delegate = nil }
        manager = nil
        chains.removeAll()
        ledgers.removeAll()
        writeLengths.removeAll()
        attributes = RadioAttributes()
    }

    // MARK: BluetoothRadio

    func radioNeeded() {
        assertOnQueue()
        guard !released, manager == nil, iosPower == .unknown else { return }
        #if targetEnvironment(simulator)
        // The Simulator has no radio and makes no manager: the guest sees Bluetooth that is not supported.
        iosPower = .unsupported
        outbox.attribution.post(.power(.unsupported))
        outbox.schedule()
        #else
        facts.managerCreated = true
        facts.authorizationAtCreation = RadioMapping.authorization(CBManager.authorization)
        manager = CBCentralManager(
            delegate: self, queue: queue, options: [CBCentralManagerOptionShowPowerAlertKey: true])
        #endif
    }

    func setScanning(_ on: Bool, allowDuplicates: Bool) {
        assertOnQueue()
        guard !released, let manager else { return }
        if on {
            guard iosPower == .on else { return }
            manager.scanForPeripherals(
                withServices: nil, options: [CBCentralManagerScanOptionAllowDuplicatesKey: allowDuplicates])
        } else {
            manager.stopScan()
        }
    }

    func connect(_ peer: PeerKey, _ operation: RadioOperation) {
        assertOnQueue()
        guard !released else { return }
        guard let peripheral = knownPeripheral(peer) else {
            // The refusal is a report like any other: the bridge's cancel and the power leaving withdraw it.
            facts.connectsWithoutPeripheral += 1
            outbox.attribution.refuseConnect(peer, operation, .connectionFailed)
            outbox.schedule()
            return
        }
        perform(outbox.attribution.connect(peer, operation, state: RadioMapping.peripheralState(peripheral.state)))
        outbox.schedule()
    }

    func cancelConnect(_ peer: PeerKey, _ operation: RadioOperation) {
        assertOnQueue()
        guard !released else { return }
        perform(outbox.attribution.cancelConnect(peer, operation))
        outbox.schedule()
    }

    func disconnect(_ peer: PeerKey, _ operation: RadioOperation) {
        assertOnQueue()
        guard !released else { return }
        perform(outbox.attribution.disconnect(peer, operation))
        outbox.schedule()
    }

    func discover(_ peer: PeerKey, _ operation: RadioOperation) {
        assertOnQueue()
        guard !released else { return }
        perform(outbox.attribution.discover(peer, operation))
        outbox.schedule()
    }

    func read(_ peer: PeerKey, _ attribute: AttributeID) {
        assertOnQueue()
        guard !released else { return }
        switch attributes.read(peer, attribute) {
        case .refuse(let error):
            say(.value(peer, attribute, .failure(error ?? .other)))
        case .issue(let token):
            guard let peripheral = sightings.object(for: peer) else {
                if case .read(let id) = attributes.valueArrived(token, .failed) {
                    say(.value(peer, id, .failure(.peripheralDisconnected)))
                }
                return
            }
            if let characteristic = token.object as? CBCharacteristic {
                peripheral.readValue(for: characteristic)
            } else if let descriptor = token.object as? CBDescriptor {
                peripheral.readValue(for: descriptor)
            }
        }
    }

    func write(_ peer: PeerKey, _ attribute: AttributeID, _ value: [UInt8], withResponse: Bool) {
        assertOnQueue()
        guard !released else { return }
        switch attributes.write(peer, attribute, withResponse: withResponse) {
        case .refuse(let error):
            guard withResponse else { return }
            say(.wrote(peer, attribute, error ?? .other))
        case .issue(let token):
            let data = Data(value.prefix(BluetoothLimits.attributeValue))
            guard let peripheral = sightings.object(for: peer) else {
                if withResponse, let id = attributes.writeAnswered(token) {
                    say(.wrote(peer, id, .peripheralDisconnected))
                }
                return
            }
            if let characteristic = token.object as? CBCharacteristic {
                peripheral.writeValue(data, for: characteristic, type: withResponse ? .withResponse : .withoutResponse)
            } else if withResponse, let descriptor = token.object as? CBDescriptor {
                peripheral.writeValue(data, for: descriptor)
            } else if withResponse, let id = attributes.writeAnswered(token) {
                say(.wrote(peer, id, .other))
            }
        }
    }

    func setNotify(_ peer: PeerKey, _ characteristic: AttributeID, _ on: Bool) {
        assertOnQueue()
        guard !released else { return }
        switch attributes.setNotify(peer, characteristic, on) {
        case .refuse(let error):
            say(.notifyState(peer, characteristic, error))
        case .issue(let token):
            if let peripheral = sightings.object(for: peer), let object = token.object as? CBCharacteristic {
                peripheral.setNotifyValue(on, for: object)
            } else if let id = attributes.notifyAnswered(token) {
                say(.notifyState(peer, id, .other))
            }
        }
    }

    func readRSSI(_ peer: PeerKey) {
        assertOnQueue()
        guard !released else { return }
        sightings.object(for: peer)?.readRSSI()
    }

    func canSendWriteWithoutResponse(_ peer: PeerKey) -> Bool {
        assertOnQueue()
        return sightings.object(for: peer)?.canSendWriteWithoutResponse ?? false
    }

    func maximumWriteLength(_ peer: PeerKey, withResponse: Bool) -> Int {
        assertOnQueue()
        guard let peripheral = sightings.object(for: peer) else { return 20 }
        return peripheral.maximumWriteValueLength(for: withResponse ? .withResponse : .withoutResponse)
    }

    // MARK: What the attribution says

    /// `callbackPeripheral` is the object a callback of Core Bluetooth named: a connection nobody wants is ended on that
    /// object, whether or not the radio still keeps the peripheral.
    private func perform(_ actions: [RadioAttribution.Action], callbackPeripheral: CBPeripheral? = nil) {
        for action in actions {
            switch action {
            case .connectPeripheral(let peer):
                if let peripheral = sightings.object(for: peer) { manager?.connect(peripheral, options: nil) }
            case .cancelPeripheralConnection(let peer):
                // The link is the bridge's no more: what its ids named is gone.
                attributes.peerEnded(peer)
                writeLengths[peer] = nil
                if let peripheral = sightings.cancelTarget(for: peer, callback: callbackPeripheral) {
                    manager?.cancelPeripheralConnection(peripheral)
                }
            case .startChain(let peer):
                startChain(peer)
            case .abandonChain(let peer):
                dropChain(peer)
            }
        }
    }

    /// What the radio has to say of its own waits in the outbox, in order with the reports, and is said from a block
    /// posted on the queue.
    private func say(_ event: RadioEvent) {
        outbox.attribution.post(event)
        outbox.schedule()
    }

    // MARK: Peripherals

    private func knownPeripheral(_ peer: PeerKey) -> CBPeripheral? {
        if let peripheral = sightings.object(for: peer) { return peripheral }
        // An object from the manager's last life is invalid: only a manager that is on hands out ones to use.
        guard iosPower == .on, let manager,
            let peripheral = manager.retrievePeripherals(withIdentifiers: [RadioMapping.identifier(of: peer)]).first
        else { return nil }
        return remember(peripheral) ? sightings.object(for: peer) : nil
    }

    /// Keeps the peripheral, up to `BluetoothLimits.peerKeys` of them: the oldest sighting with nothing live goes. An
    /// object the system made new for a peripheral the radio keeps replaces the kept one when nothing uses it.
    @discardableResult
    private func remember(_ peripheral: CBPeripheral) -> Bool {
        let key = RadioMapping.peerKey(peripheral.identifier)
        let result = sightings.remember(
            peripheral, for: key, at: clock(), limit: BluetoothLimits.peerKeys,
            isIdle: { [outbox] key, object in object.state == .disconnected && !outbox.attribution.isBusy(key) })
        for dropped in result.dropped {
            dropped.object.delegate = nil
            writeLengths[dropped.key] = nil
            // Its calls were its own: nothing answers them on the next object.
            ledgers[dropped.key] = nil
        }
        facts.peripheralsEvicted = sightings.evicted
        if result.kept { peripheral.delegate = self }
        return result.kept
    }

    /// The system made every peripheral object invalid (the manager's state fell below powered off): none is kept,
    /// asked for, or passed to a connect again, and what their ids named is gone. Fresh objects come from a sighting or
    /// from the manager once it is on.
    private func forgetPeripherals() {
        for given in sightings.removeAll() {
            given.object.delegate = nil
            attributes.peerEnded(given.key)
            dropChain(given.key)
        }
        ledgers.removeAll()
        writeLengths.removeAll()
    }

    // MARK: Discovery

    private func startChain(_ peer: PeerKey) {
        guard let peripheral = sightings.object(for: peer), peripheral.state == .connected else {
            perform(outbox.attribution.chainEnded(peer, .failure(.peripheralDisconnected)))
            return
        }
        var chain = DiscoveryChain<RadioToken>(peerName: peripheral.name)
        let step = chain.start()
        chains[peer] = chain
        issue(step, on: peripheral)
    }

    private func dropChain(_ peer: PeerKey) {
        // A call the chain was waiting to make is not made when the late answer of the one before it comes.
        if var ledger = ledgers[peer] {
            ledger.cancelDeferred()
            ledgers[peer] = ledger
        }
        guard let chain = chains.removeValue(forKey: peer) else { return }
        chainCounters.add(chain.counters)
    }

    /// A call of the chain: made now, or when the answer to the same call of an abandoned chain has come.
    private func issue(_ step: DiscoveryChain<RadioToken>.Step, on peripheral: CBPeripheral) {
        let peer = RadioMapping.peerKey(peripheral.identifier)
        var ledger = ledgers[peer] ?? DiscoveryLedger()
        let decision = ledger.issue(step, at: clock())
        ledgers[peer] = ledger
        if decision == .now { call(step, on: peripheral) }
    }

    private func call(_ step: DiscoveryChain<RadioToken>.Step, on peripheral: CBPeripheral) {
        switch step {
        case .discoverServices:
            peripheral.discoverServices(nil)
        case .discoverIncludedServices(let token):
            if let service = token.object as? CBService { peripheral.discoverIncludedServices(nil, for: service) }
        case .discoverCharacteristics(let token):
            if let service = token.object as? CBService { peripheral.discoverCharacteristics(nil, for: service) }
        case .discoverDescriptors(let token):
            if let characteristic = token.object as? CBCharacteristic { peripheral.discoverDescriptors(for: characteristic) }
        }
    }

    /// Hands the chain a callback (the answer to `answered`) and does what it says next. The late answer of an abandoned
    /// chain's call is not the chain's: it is drained here, and the call the chain waited to make is made.
    private func step(
        _ peripheral: CBPeripheral, answered: DiscoveryChain<RadioToken>.Step,
        _ body: (inout DiscoveryChain<RadioToken>) -> DiscoveryChain<RadioToken>.Outcome
    ) {
        let peer = RadioMapping.peerKey(peripheral.identifier)
        // An object the system made invalid is nobody's.
        guard sightings.object(for: peer) === peripheral else { return }
        var ledger = ledgers[peer] ?? DiscoveryLedger()
        let route = ledger.callback(answered, at: clock())
        ledgers[peer] = ledger.isEmpty ? nil : ledger
        if case .drained(let again) = route {
            if let again { call(again, on: peripheral) }
            return
        }
        guard var chain = chains[peer] else { return }
        let outcome = body(&chain)
        chains[peer] = chain
        switch outcome {
        case .next(let step):
            issue(step, on: peripheral)
        case .finished(let tree):
            dropChain(peer)
            let result = attributes.install(peer, tree)
            sampleWriteLength(peer, peripheral, afterDiscovery: true)
            perform(outbox.attribution.chainEnded(peer, result))
        case .failed(let error):
            dropChain(peer)
            perform(outbox.attribution.chainEnded(peer, .failure(error)))
        case .unsolicited:
            break
        }
    }

    /// The most the radio writes in one operation, for the report: at the connection, and after the first discovery.
    private func sampleWriteLength(_ peer: PeerKey, _ peripheral: CBPeripheral, afterDiscovery: Bool) {
        let withResponse = peripheral.maximumWriteValueLength(for: .withResponse)
        let withoutResponse = peripheral.maximumWriteValueLength(for: .withoutResponse)
        for value in [withResponse, withoutResponse] {
            facts.writeLengthSmallest = min(facts.writeLengthSmallest ?? value, value)
            facts.writeLengthLargest = max(facts.writeLengthLargest ?? value, value)
        }
        if afterDiscovery {
            if let before = writeLengths[peer], withResponse > before.withResponse || withoutResponse > before.withoutResponse {
                facts.writeLengthGrew += 1
            }
        } else {
            writeLengths[peer] = (withResponse, withoutResponse)
        }
    }

    // MARK: CBCentralManagerDelegate

    /// A callback of Core Bluetooth: on the queue, ignored once released. What it caused waits in the outbox and is
    /// said after the callback returns (the pass also gives the session its bookkeeping).
    private func callback(_ body: () -> Void) {
        assertOnQueue()
        guard !released else { return }
        body()
        outbox.touch()
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        callback {
            let invalidated = RadioMapping.invalidatesPeripherals(central.state)
            guard let power = RadioMapping.power(central.state) else {
                if invalidated { forgetPeripherals() }
                return
            }
            let wasOn = iosPower == .on
            iosPower = power
            if power == .on {
                outbox.attribution.powerOn()
            } else if wasOn {
                // What the attribution held is over, and what ids named is gone; Core Bluetooth stopped the scan.
                perform(outbox.attribution.powerLeftOn())
                for peer in sightings.keys {
                    attributes.peerEnded(peer)
                    dropChain(peer)
                }
                writeLengths.removeAll()
            }
            if invalidated { forgetPeripherals() }
            outbox.attribution.post(.power(power))
        }
    }

    func centralManager(
        _ central: CBCentralManager, didDiscover peripheral: CBPeripheral, advertisementData: [String: Any], rssi RSSI: NSNumber
    ) {
        callback {
            guard remember(peripheral) else { return }
            let mapped = RadioMapping.advertisement(
                peer: RadioMapping.peerKey(peripheral.identifier), data: advertisementData, rssi: RSSI)
            facts.advertisementsMapped += 1
            facts.advertisementFieldsOmitted += mapped.omitted
            outbox.attribution.post(.advertisement(mapped.advertisement))
        }
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        callback {
            let peer = RadioMapping.peerKey(peripheral.identifier)
            // A connection of an object the radio replaced or let go of is nobody's: the connect the attribution holds
            // for the peer was made on the kept object. It is ended where it stands.
            guard sightings.isKept(peripheral, for: peer) else {
                manager?.cancelPeripheralConnection(peripheral)
                return
            }
            perform(outbox.attribution.didConnect(peer), callbackPeripheral: peripheral)
            // A connection that stays is sampled; one that was just ended is no link.
            if outbox.attribution.isConnected(peer) { sampleWriteLength(peer, peripheral, afterDiscovery: false) }
        }
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: (any Error)?) {
        callback {
            let peer = RadioMapping.peerKey(peripheral.identifier)
            // The failure of an object that is not the kept one is that object's own, whatever the kept one is doing.
            guard sightings.isKept(peripheral, for: peer) else { return }
            perform(outbox.attribution.didFailToConnect(peer, RadioMapping.error(error) ?? .connectionFailed))
            // A failure the attribution ignored (the connection that stands is another connect's) ends nothing: only
            // what the attribution ended has its attribute ids, write lengths and pending reads cleared.
            guard !outbox.attribution.isConnected(peer) else { return }
            attributes.peerEnded(peer)
            writeLengths[peer] = nil
        }
    }

    func centralManager(_ central: CBCentralManager, didDisconnectPeripheral peripheral: CBPeripheral, error: (any Error)?) {
        callback {
            let peer = RadioMapping.peerKey(peripheral.identifier)
            // Likewise the disconnection: an object the radio replaced or let go of ends nothing the kept one has.
            guard sightings.isKept(peripheral, for: peer) else { return }
            let state = RadioMapping.peripheralState(peripheral.state)
            perform(outbox.attribution.didDisconnect(peer, RadioMapping.error(error), state: state))
            // A disconnection while the peripheral says connected belongs to an earlier connection: the current
            // one, and what its ids name, stand.
            guard state != .connected else { return }
            attributes.peerEnded(peer)
            dropChain(peer)
            writeLengths[peer] = nil
        }
    }

    // MARK: CBPeripheralDelegate

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: (any Error)?) {
        callback {
            let all = peripheral.services ?? []
            let infos = all.prefix(BluetoothLimits.tableServices).compactMap { service in
                RadioMapping.uuid(service.uuid).map { DiscoveryChain<RadioToken>.ServiceInfo(token: RadioToken(service), uuid: $0) }
            }
            step(peripheral, answered: .discoverServices) { $0.servicesDiscovered(Array(infos), total: all.count, error: RadioMapping.error(error)) }
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverIncludedServicesFor service: CBService, error: (any Error)?) {
        callback {
            let all = service.includedServices ?? []
            let infos = all.prefix(BluetoothLimits.tableServices).compactMap { included in
                RadioMapping.uuid(included.uuid).map { DiscoveryChain<RadioToken>.ServiceInfo(token: RadioToken(included), uuid: $0) }
            }
            step(peripheral, answered: .discoverIncludedServices(RadioToken(service))) {
                $0.includedServicesDiscovered(
                    for: RadioToken(service), Array(infos), total: all.count, error: RadioMapping.error(error))
            }
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: (any Error)?) {
        callback {
            let all = service.characteristics ?? []
            let infos = all.prefix(BluetoothLimits.attributeHandles / 2).compactMap { characteristic in
                RadioMapping.uuid(characteristic.uuid).map {
                    DiscoveryChain<RadioToken>.CharacteristicInfo(
                        token: RadioToken(characteristic), uuid: $0, properties: RadioMapping.properties(characteristic.properties))
                }
            }
            step(peripheral, answered: .discoverCharacteristics(RadioToken(service))) {
                $0.characteristicsDiscovered(
                    for: RadioToken(service), Array(infos), total: all.count, error: RadioMapping.error(error))
            }
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverDescriptorsFor characteristic: CBCharacteristic, error: (any Error)?) {
        callback {
            let all = characteristic.descriptors ?? []
            let infos = all.prefix(BluetoothLimits.descriptorsPerCharacteristic).compactMap { descriptor in
                RadioMapping.uuid(descriptor.uuid).map { DiscoveryChain<RadioToken>.DescriptorInfo(token: RadioToken(descriptor), uuid: $0) }
            }
            step(peripheral, answered: .discoverDescriptors(RadioToken(characteristic))) {
                $0.descriptorsDiscovered(
                    for: RadioToken(characteristic), Array(infos), total: all.count, error: RadioMapping.error(error))
            }
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: (any Error)?) {
        callback { value(peripheral, RadioToken(characteristic), RadioMapping.bytes(characteristic.value), error) }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor descriptor: CBDescriptor, error: (any Error)?) {
        callback {
            let mapped = RadioMapping.descriptorValue(descriptor.value)
            switch mapped.kind {
            case .string: facts.descriptorValuesString += 1
            case .number: facts.descriptorValuesNumber += 1
            case .data: facts.descriptorValuesData += 1
            case .other: facts.descriptorValuesOther += 1
            }
            value(peripheral, RadioToken(descriptor), mapped.bytes, error)
        }
    }

    /// A value of a characteristic or a descriptor: the answer to the oldest read of it, else a notification.
    private func value(_ peripheral: CBPeripheral, _ token: RadioToken, _ bytes: [UInt8], _ error: (any Error)?) {
        let peer = RadioMapping.peerKey(peripheral.identifier)
        let mapped = RadioMapping.error(error)
        let outcome: RadioAttributes<RadioToken>.ReadOutcome
        if let code = RadioMapping.attCode(error) {
            outcome = .attError(code)
        } else {
            outcome = error == nil ? .value : .failed
        }
        switch attributes.valueArrived(token, outcome) {
        case .read(let id):
            outbox.attribution.post(.value(peer, id, mapped.map { Result<[UInt8], RadioError>.failure($0) } ?? .success(bytes)))
        case .notification(let id):
            // An error with no read to answer says nothing the bridge could use.
            if mapped == nil { outbox.attribution.post(.value(peer, id, .success(bytes))) }
        case .unmatched:
            break
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic, error: (any Error)?) {
        callback { written(peripheral, RadioToken(characteristic), error) }
    }

    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor descriptor: CBDescriptor, error: (any Error)?) {
        callback { written(peripheral, RadioToken(descriptor), error) }
    }

    private func written(_ peripheral: CBPeripheral, _ token: RadioToken, _ error: (any Error)?) {
        guard let id = attributes.writeAnswered(token) else { return }
        outbox.attribution.post(.wrote(RadioMapping.peerKey(peripheral.identifier), id, RadioMapping.error(error)))
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateNotificationStateFor characteristic: CBCharacteristic, error: (any Error)?) {
        callback {
            guard let id = attributes.notifyAnswered(RadioToken(characteristic)) else { return }
            outbox.attribution.post(.notifyState(RadioMapping.peerKey(peripheral.identifier), id, RadioMapping.error(error)))
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didModifyServices invalidatedServices: [CBService]) {
        callback { outbox.attribution.post(.servicesChanged(RadioMapping.peerKey(peripheral.identifier))) }
    }

    func peripheralIsReady(toSendWriteWithoutResponse peripheral: CBPeripheral) {
        callback { outbox.attribution.post(.readyToWrite(RadioMapping.peerKey(peripheral.identifier))) }
    }

    func peripheral(_ peripheral: CBPeripheral, didReadRSSI RSSI: NSNumber, error: (any Error)?) {
        callback {
            guard error == nil else { return }
            outbox.attribution.post(.rssi(RadioMapping.peerKey(peripheral.identifier), Int8(clamping: RSSI.intValue)))
        }
    }
}

#endif
