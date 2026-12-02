// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The commands: parsing, the controller's answer, and what each changes. Every
/// command is answered on receipt, and a result of the radio comes later as an
/// event.
extension HciController {
    // MARK: Reset

    /// The controller as after Reset: masks, scan, accept list, stored values,
    /// links and pending connects all go, silently, and the layer below drops
    /// its links, connects and scan.
    func resetController() {
        counters.linksEndedByReset += state.links.count
        // The links go with their handles' grace: the guest's packets for them are still on the stream.
        for handle in state.links.keys.sorted() { noteEnded(handle) }
        let hadWanted = !state.wanted.isEmpty
        let lastScanStart = state.lastScanStart
        state = HciControllerState()
        state.lastScanStart = lastScanStart
        if hadWanted { layer { $0.setWanted([]) } }
        layer { $0.reset() }
    }

    // MARK: Answers

    func complete(_ opcode: UInt16, _ returnParameters: [UInt8]) {
        emit(HciEvents.commandComplete(opcode: opcode, returnParameters: returnParameters))
    }

    func status(_ opcode: UInt16, _ status: UInt8) {
        emit(HciEvents.commandStatus(opcode: opcode, status: status))
    }

    func uint16(_ bytes: [UInt8], _ offset: Int) -> UInt16 {
        UInt16(bytes[offset]) | UInt16(bytes[offset + 1]) << 8
    }

    func uint64(_ bytes: [UInt8], _ offset: Int) -> UInt64 {
        (0..<8).reduce(0) { $0 | UInt64(bytes[offset + $1]) << UInt64(8 * $1) }
    }

    /// The command's answer type with an error status (and zeros for the rest
    /// of the return parameters, so the event keeps its length).
    func refuse(_ spec: HciCommandSpec, _ code: UInt8) {
        switch spec.answer {
        case .complete(let length):
            complete(spec.opcode, [code] + [UInt8](repeating: 0, count: length - 1))
        case .status:
            status(spec.opcode, code)
        }
    }

    // MARK: Executing

    func execute(opcode: UInt16, parameters: [UInt8]) {
        counters.commandsAnswered += 1
        guard let spec = HciCommandTable.byOpcode[opcode] else { return answerUnknown(opcode) }
        guard parameters.count >= spec.minimumParameters else {
            counters.commandsTooShort += 1
            return refuse(spec, 0x12)
        }
        run(spec, parameters)
    }

    /// A command that is not handled: Command Status for the ones the
    /// specification answers with it (and the vendor commands), else Command
    /// Complete, both "Unknown HCI Command". Each opcode is logged once.
    func answerUnknown(_ opcode: UInt16) {
        counters.unknownCommands += 1
        if !counters.unknownOpcodes.contains(opcode), counters.unknownOpcodes.count < BluetoothLimits.unknownOpcodesKept {
            counters.unknownOpcodes.append(opcode)
            log("bluetooth: unknown opcode \(String(opcode, radix: 16))")
        }
        if HciCommandTable.answersWithStatus(opcode) {
            status(opcode, 0x01)
        } else {
            complete(opcode, [0x01])
        }
    }

    func run(_ spec: HciCommandSpec, _ p: [UInt8]) {
        let opcode = spec.opcode
        func ok(_ more: [UInt8] = []) { complete(opcode, [0] + more) }
        func bad(_ code: UInt8 = 0x12) { refuse(spec, code) }
        func value(_ number: UInt64) -> [UInt8] { HciEvents.le64(number) }

        switch spec.action {
        case .reset:
            resetController()
            ok()
        case .setEventMask:
            state.mask.primary = uint64(p, 0)
            ok()
        case .setEventMaskPage2:
            state.mask.page2 = uint64(p, 0)
            ok()
        case .leSetEventMask:
            state.mask.le = uint64(p, 0)
            ok()
        case .writeLEHostSupport:
            guard p[0] <= 1, p[1] <= 1 else { return bad() }
            setHostFeature(HciController.leHostBit, p[0] == 1)
            setHostFeature(HciController.simultaneousHostBit, p[1] == 1)
            ok()
        case .writeSimplePairing:
            guard p[0] <= 1 else { return bad() }
            setHostFeature(HciController.secureSimplePairingBit, p[0] == 1)
            ok()
        case .writeSecureConnectionsHost:
            guard p[0] <= 1 else { return bad() }
            setHostFeature(HciController.secureConnectionsHostBit, p[0] == 1)
            ok()

        // Informational
        case .readLocalVersion:
            // HCI version, revision, LMP version, company, LMP subversion
            ok([HciController.version, 0, 0, HciController.version] + HciEvents.le16(HciController.company) + [0, 0])
        case .readLocalCommands:
            ok(HciCommandTable.supportedBitmap)
        case .readLocalFeatures:
            ok(value(HciController.lmpFeatures))
        case .readLocalExtendedFeatures:
            switch p[0] {
            case 0: ok([0, 2] + value(HciController.lmpFeatures))
            case 1: ok([1, 2] + value(state.hostFeatures))
            case 2: ok([2, 2] + value(0))
            default: bad()
            }
        case .readBufferSize:
            // ACL length and count, then none for voice
            ok(
                HciEvents.le16(HciController.bredrBufferLength) + [0] + HciEvents.le16(HciController.bredrBuffers)
                    + HciEvents.le16(0))
        case .readBDADDR:
            ok(address.bytes)
        case .leReadBufferSize:
            ok(HciEvents.le16(UInt16(BluetoothLimits.aclData)) + [UInt8(BluetoothLimits.leCredits)])
        case .leReadFeatures:
            ok(value(HciController.leFeatures))
        case .leReadStates:
            ok(value(HciController.leStates))
        case .leReadAcceptListSize:
            ok([UInt8(BluetoothLimits.acceptList)])
        case .leReadAdvertisingTxPower:
            ok([0])
        case .leRand:
            var bytes = random(8)
            while bytes.count < 8 { bytes.append(0) }
            ok(Array(bytes.prefix(8)))

        // Stored values
        case .writeLocalName:
            let name = p[0..<248].prefix { $0 != 0 }
            state.localName = Array(name) + [UInt8](repeating: 0, count: 248 - name.count)
            ok()
        case .readLocalName:
            ok(state.localName)
        case .writeClassOfDevice:
            state.classOfDevice = Array(p[0..<3])
            ok()
        case .readClassOfDevice:
            ok(state.classOfDevice)
        case .writePageTimeout:
            let timeout = uint16(p, 0)
            guard timeout != 0 else { return bad() }
            state.pageTimeout = timeout
            ok()
        case .readPageTimeout:
            ok(HciEvents.le16(state.pageTimeout))
        case .writeScanEnable:
            guard p[0] <= 3 else { return bad() }
            state.scanEnable = p[0]
            ok()
        case .readScanEnable:
            ok([state.scanEnable])
        case .acceptAndIgnore:
            guard acceptedSetting(opcode, p) else { return bad() }
            ok()
        case .deleteStoredLinkKey:
            ok([0, 0])
        case .hostNumberOfCompletedPackets:
            // The one command with no event of its own, unless it is malformed: a handle count, then each
            // handle with its count of packets.
            guard p[0] >= 1, p.count == 1 + 4 * Int(p[0]) else { return bad() }
        case .leSetRandomAddress:
            state.randomAddress = Array(p[0..<6])
            ok()
        case .leSetHostChannelClassification:
            // 37 channels: the top three bits of the fifth byte are reserved
            guard p[4] <= 0x1f, p[0..<5].contains(where: { $0 != 0 }) else { return bad() }
            ok()

        // Advertising: stored, nothing is transmitted
        case .leSetAdvertisingParameters:
            let minimum = uint16(p, 0), maximum = uint16(p, 2)
            let intervals = p[4] == 1 || (minimum >= 0x20 && maximum >= minimum && maximum <= 0x4000)
            guard p[4] <= 4, intervals, p[5] <= 3, p[6] <= 1, (1...7).contains(p[13]), p[14] <= 3 else { return bad() }
            ok()
        case .leSetAdvertisingData, .leSetScanResponseData:
            let length = Int(p[0])
            guard length <= 31 else { return bad() }
            if spec.action == .leSetAdvertisingData {
                state.advertisingData = Array(p[1..<1 + length])
            } else {
                state.scanResponseData = Array(p[1..<1 + length])
            }
            ok()
        case .leSetAdvertisingEnable:
            guard p[0] <= 1 else { return bad() }
            state.advertisingEnabled = p[0] == 1
            ok()

        // Scanning
        case .leSetScanParameters:
            let interval = uint16(p, 1), window = uint16(p, 3)
            let ranges = (0x0004...0x4000).contains(interval) && (0x0004...0x4000).contains(window) && window <= interval
            guard p[0] <= 1, ranges, p[5] <= 3, p[6] <= 1 else { return bad() }
            guard !state.scanEnabled else { return bad(0x0c) }
            state.scanActive = p[0] == 1
            state.scanFilterPolicy = p[6]
            ok()
        case .leSetScanEnable:
            guard p[0] <= 1, p[1] <= 1 else { return bad() }
            if p[0] == 1 {
                // Enabling again restarts the duplicate filter
                state.filterDuplicates = p[1] == 1
                state.duplicates.removeAll()
            }
            state.scanEnabled = p[0] == 1
            ok()
            applyScan()

        // The accept list
        case .leClearAcceptList:
            guard !acceptListInUse else { return bad(0x0c) }
            state.acceptList.removeAll()
            ok()
        case .leAddAcceptList:
            guard p[0] <= 1 else { return bad() }
            guard !acceptListInUse else { return bad(0x0c) }
            let entry = HciAddress(type: p[0], bytes: Array(p[1..<7]))
            if !state.acceptList.contains(entry) {
                guard state.acceptList.count < BluetoothLimits.acceptList else { return bad(0x07) }
                state.acceptList.append(entry)
            }
            ok()
        case .leRemoveAcceptList:
            guard p[0] <= 1 else { return bad() }
            guard !acceptListInUse else { return bad(0x0c) }
            let entry = HciAddress(type: p[0], bytes: Array(p[1..<7]))
            state.acceptList.removeAll { $0 == entry }
            ok()

        // Connections
        case .leCreateConnection:
            createLEConnection(p)
        case .leCreateConnectionCancel:
            guard state.pending != nil else { return bad(0x0c) }
            cancelAttempts()
            state.pending = nil
            endWanted()
            ok()
            emit(
                HciEvents.leConnectionComplete(
                    status: 0x02, handle: 0, peer: HciAddress(type: 0, bytes: []), interval: 0, latency: 0, timeout: 0))
        case .disconnect:
            let handle = uint16(p, 0)
            guard let ended = removeLink(handle) else { return bad(0x02) }
            status(opcode, 0)
            guard violation == nil else { return }
            counters.linksEndedByGuest += 1
            holdOff(ended.address)
            layer { $0.disconnect(handle: handle) }
            fillSlots()
            emit(HciEvents.disconnectionComplete(handle: handle, reason: 0x16))
        case .leConnectionUpdate:
            let handle = uint16(p, 0)
            let minimum = uint16(p, 2), maximum = uint16(p, 4), latency = uint16(p, 6), timeout = uint16(p, 8)
            guard connectionParametersAreValid(minimum: minimum, maximum: maximum, latency: latency, timeout: timeout) else {
                return bad()
            }
            guard state.links[handle] != nil else { return bad(0x02) }
            status(opcode, 0)
            emit(
                HciEvents.leConnectionUpdateComplete(
                    status: 0, handle: handle, interval: maximum, latency: latency, timeout: timeout))
        case .leReadRemoteFeatures:
            let handle = uint16(p, 0)
            guard state.links[handle] != nil else { return bad(0x02) }
            status(opcode, 0)
            emit(HciEvents.leReadRemoteFeaturesComplete(handle: handle, features: HciController.leFeatures))
        case .readRemoteVersion:
            let handle = uint16(p, 0)
            guard state.links[handle] != nil else { return bad(0x02) }
            status(opcode, 0)
            emit(HciEvents.readRemoteVersionComplete(handle: handle))
        case .readRSSI:
            let handle = uint16(p, 0)
            guard let known = state.links[handle] else { return complete(opcode, [0x02] + Array(p[0..<2]) + [0]) }
            let now = clock()
            if known.lastRSSIRead.map({ now < $0 || now - $0 >= BluetoothLimits.rssiRead }) ?? true {
                state.links[handle]?.lastRSSIRead = now
                layer { $0.readRSSI(handle: handle) }
            }
            complete(opcode, [0] + Array(p[0..<2]) + [UInt8(bitPattern: state.links[handle]?.rssi ?? 127)])
        case .leStartEncryption:
            // Pairing is refused, so no key exists.
            bad(0x0c)

        // BR/EDR: nothing is there to find or to connect
        case .inquiry:
            let lap = UInt32(p[0]) | UInt32(p[1]) << 8 | UInt32(p[2]) << 16
            guard (0x9e8b00...0x9e8b3f).contains(lap), (1...0x30).contains(p[3]) else { return bad() }
            guard state.inquiryDeadline == nil else { return bad(0x0c) }
            status(opcode, 0)
            guard violation == nil else { return }
            let length = min(UInt64(p[3]) * 1_280_000_000, BluetoothLimits.inquiryLimit)
            state.inquiryDeadline = clock() &+ length
        case .inquiryCancel:
            guard state.inquiryDeadline != nil else { return bad(0x0c) }
            state.inquiryDeadline = nil
            ok()
        case .createConnection:
            status(opcode, 0)
            emit(HciEvents.connectionComplete(status: 0x04, address: Array(p[0..<6])))
        case .createConnectionCancel, .remoteNameRequestCancel:
            complete(opcode, [0x02] + Array(p[0..<6]))
        case .remoteNameRequest:
            status(opcode, 0)
            emit(HciEvents.remoteNameRequestComplete(status: 0x04, address: Array(p[0..<6])))
        case .perLinkRefused:
            complete(opcode, [0x02] + Array(p[0..<2]))
        }
    }

    func setHostFeature(_ bit: UInt64, _ on: Bool) {
        if on { state.hostFeatures |= bit } else { state.hostFeatures &= ~bit }
    }

    /// Whether the controller accepts the parameters of a command that has no
    /// effect (the values are kept by no one: nothing reads them).
    func acceptedSetting(_ opcode: UInt16, _ p: [UInt8]) -> Bool {
        switch opcode {
        case 0x0c05: eventFilterIsValid(p)
        case 0x0c0a, 0x0c20, 0x0c43, 0x0c47: p[0] <= 1  // PIN type, authentication, inquiry and page scan type
        case 0x0c45: p[0] <= 2  // Inquiry mode
        case 0x0c31: p[0] <= 3  // Host flow control
        case 0x0c3a: p.count >= 1 + 3 * Int(p[0])  // Current IAC LAP
        case 0x0c52: p[0] <= 1  // FEC required
        default: true
        }
    }

    /// Set Event Filter's parameters (Core Specification, Volume 4 Part E,
    /// 7.3.3): the filter type, and for a filter its condition type with the
    /// condition that goes with it (a class of device and its mask, an address,
    /// and for a connection setup filter the auto accept flag).
    func eventFilterIsValid(_ p: [UInt8]) -> Bool {
        switch p[0] {
        case 0: return p.count == 1
        case 1, 2:
            guard p.count >= 2 else { return false }
            let conditions = [0, 6, 6]  // any, class of device and mask, address
            guard Int(p[1]) < conditions.count else { return false }
            let accept = p[0] == 2 ? 1 : 0
            guard p.count == 2 + conditions[Int(p[1])] + accept else { return false }
            return accept == 0 || (1...3).contains(p[p.count - 1])
        default: return false
        }
    }

    /// The scan or a connect may not change the accept list while using it.
    var acceptListInUse: Bool {
        (state.scanEnabled && state.scanFilterPolicy == 1) || state.pending?.policy == 1
    }

    /// The ranges of the connection parameters (Core Specification, Volume 4
    /// Part E, 7.8.12): the supervision timeout, in 10 ms, must exceed twice
    /// the longest interval (in 1.25 ms) of every latency.
    func connectionParametersAreValid(minimum: UInt16, maximum: UInt16, latency: UInt16, timeout: UInt16) -> Bool {
        (6...0x0c80).contains(minimum) && (minimum...0x0c80).contains(maximum) && latency <= 0x01f3
            && (10...0x0c80).contains(timeout) && (1 + Int(latency)) * Int(maximum) < Int(timeout) * 4
    }
}
