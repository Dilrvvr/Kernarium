// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation

/// The role a key HAL (or the bootstrap) plays, and the vsock port it listens on.
public enum KeyStoreRole: UInt8, CaseIterable, Sendable {
    case keyMint = 1
    case weaver = 2
    case fingerprint = 3

    public var port: UInt16 {
        switch self {
        case .keyMint: 700
        case .weaver: 702
        case .fingerprint: 703
        }
    }

    public init?(port: UInt16) {
        guard let role = Self.allCases.first(where: { $0.port == port }) else { return nil }
        self = role
    }
}

/// Which end sent a frame.
public enum KeyStoreSender: Sendable {
    case guest
    case host
}

/// The type byte of a frame, in the order the design lists them.
public enum KeyStoreFrameType: UInt8, CaseIterable, Sendable {
    case bootstrap = 0x01
    case bootstrapAck = 0x02
    case nonce = 0x03
    case hello = 0x04
    case welcome = 0x05
    case deliver = 0x06
    case ack = 0x07
    case ready = 0x08
    case epoch = 0x09
    case locked = 0x0a
    case bindings = 0x0b
    case pendingOp = 0x0c
    case opEnd = 0x0d
    case open = 0x0e
    case chipMake = 0x0f
    case chipSign = 0x10
    case chipAgree = 0x11
    case weaverWrite = 0x12
    case weaverRead = 0x13
    case rekeyBegin = 0x14
    case rekeyRecord = 0x15
    case rekeyReplace = 0x16
    case rekeySkip = 0x17
    case rekeyLost = 0x18
    case rekeyDone = 0x19
    case auth = 0x1a
    case enroll = 0x1b
    case cancel = 0x1c
    case match = 0x1d
    case enrolled = 0x1e
    case invalidated = 0x1f
    case remove = 0x20
    case status = 0x21
    case result = 0x22

    /// The ports a frame of this type may travel on, by sender. A type with one
    /// sender has one entry; ACK has both (the guest's acknowledges DELIVER,
    /// the host's acknowledges READY), and so has REMOVE (the host names a record
    /// to delete, the guest reports the ones it deleted).
    var routes: [(sender: KeyStoreSender, ports: [UInt16])] {
        let hals: [UInt16] = [700, 702, 703]
        switch self {
        case .bootstrap: return [(.host, [704])]
        case .bootstrapAck: return [(.guest, [704])]
        case .nonce, .welcome: return [(.host, hals)]
        case .hello, .ready, .status: return [(.guest, hals)]
        case .deliver, .locked, .bindings: return [(.host, [700])]
        case .ack: return [(.guest, [700]), (.host, hals)]
        case .epoch, .pendingOp, .opEnd, .open, .chipMake, .chipSign, .chipAgree: return [(.guest, [700])]
        case .weaverWrite, .weaverRead, .rekeyRecord: return [(.guest, [702])]
        case .rekeyBegin, .rekeyReplace, .rekeySkip, .rekeyLost, .rekeyDone: return [(.host, [702])]
        case .auth, .enroll, .cancel: return [(.guest, [703])]
        case .match, .enrolled, .invalidated: return [(.host, [703])]
        case .remove: return [(.host, [703]), (.guest, [703])]
        case .result: return [(.host, hals)]
        }
    }
}

/// Why a frame was refused. `reason` is the code the golden fixture uses.
public enum KeyStoreWireError: Error, Equatable, Sendable {
    case badMagic
    case badVersion(UInt8)
    case reservedNotZero
    case unknownType(UInt8)
    /// The frame is shorter or longer than its header says, or the header
    /// announces more than the maximum payload.
    case badSize
    case wrongSender(KeyStoreFrameType)
    case wrongPort(KeyStoreFrameType, UInt16)
    /// A field is missing, left over, or outside what the layout allows.
    case badField(String)
    /// A frame that names a role names one that does not own the port.
    case wrongRole(KeyStoreFrameType)

    public var reason: String {
        switch self {
        case .badMagic: "magic"
        case .badVersion: "version"
        case .reservedNotZero: "reserved"
        case .unknownType: "type"
        case .badSize: "size"
        case .wrongSender: "sender"
        case .wrongPort: "port"
        case .badField: "field"
        case .wrongRole: "role"
        }
    }
}

public enum KeyStoreWire {
    public static let magic: [UInt8] = Array("KNKS".utf8)
    public static let version: UInt8 = 1
    public static let headerSize = 16
    public static let maximumPayload = 16_384
    public static let bootstrapPort: UInt16 = 704
    /// Roles' ports, and the bootstrap's.
    public static let ports: [UInt16] = [700, 702, 703, 704]
}

// MARK: - Payload types

public struct KeyStoreTokens: Equatable, Sendable {
    public var keyMint: [UInt8]
    public var weaver: [UInt8]
    public var fingerprint: [UInt8]

    public init(keyMint: [UInt8], weaver: [UInt8], fingerprint: [UInt8]) {
        self.keyMint = keyMint
        self.weaver = weaver
        self.fingerprint = fingerprint
    }

    public func token(for role: KeyStoreRole) -> [UInt8] {
        switch role {
        case .keyMint: keyMint
        case .weaver: weaver
        case .fingerprint: fingerprint
        }
    }
}

public struct KeyStoreBootstrap: Equatable, Sendable {
    public var bootID: [UInt8]
    public var tokens: KeyStoreTokens

    public init(bootID: [UInt8], tokens: KeyStoreTokens) {
        self.bootID = bootID
        self.tokens = tokens
    }
}

public struct KeyStoreHello: Equatable, Sendable {
    public var role: KeyStoreRole
    public var bootID: [UInt8]
    public var proof: [UInt8]

    public init(role: KeyStoreRole, bootID: [UInt8], proof: [UInt8]) {
        self.role = role
        self.bootID = bootID
        self.proof = proof
    }
}

public struct KeyStoreWelcome: Equatable, Sendable {
    public var storeTag: [UInt8]
    public var generation: UInt32
    public var epoch: UInt32
    public var flags: UInt32
    /// The current `pin` key id; read by the Weaver HAL only, zeros elsewhere.
    public var pinKeyID: [UInt8]

    public init(storeTag: [UInt8], generation: UInt32, epoch: UInt32, flags: UInt32, pinKeyID: [UInt8]) {
        self.storeTag = storeTag
        self.generation = generation
        self.epoch = epoch
        self.flags = flags
        self.pinKeyID = pinKeyID
    }
}

public enum KeyStoreBindingKind: UInt8, Sendable {
    /// The `faceb` key of one enrolment: the identifier is an authenticator ID.
    case bind = 1
    /// The user's `facea` key on this device: the identifier is the secure ID.
    case any = 2
}

public struct KeyStoreBinding: Equatable, Sendable {
    public var kind: KeyStoreBindingKind
    public var user: UInt32
    public var bindingID: [UInt8]
    public var identifier: UInt64

    public init(kind: KeyStoreBindingKind, user: UInt32, bindingID: [UInt8], identifier: UInt64) {
        self.kind = kind
        self.user = user
        self.bindingID = bindingID
        self.identifier = identifier
    }
}

public struct KeyStoreDelivery: Equatable, Sendable {
    /// The store and generation the keys belong to: a HAL that already holds
    /// keys accepts a re-delivery only when both match its own.
    public var storeTag: [UInt8]
    public var generation: UInt32
    public var root: [UInt8]
    public var assertionKey: [UInt8]
    /// The class C branch: one predicate chosen by the host; clear until the probe passes.
    public var classCBranch: Bool
    public var bindings: [KeyStoreBinding]

    public init(
        storeTag: [UInt8], generation: UInt32, root: [UInt8], assertionKey: [UInt8], classCBranch: Bool,
        bindings: [KeyStoreBinding]
    ) {
        self.storeTag = storeTag
        self.generation = generation
        self.root = root
        self.assertionKey = assertionKey
        self.classCBranch = classCBranch
        self.bindings = bindings
    }
}

public struct KeyStoreForeignRecord: Equatable, Sendable {
    public var slot: UInt32
    public var sha256: [UInt8]

    public init(slot: UInt32, sha256: [UInt8]) {
        self.slot = slot
        self.sha256 = sha256
    }
}

/// An enrolment as the fingerprint HAL records it, or as the host names one to remove.
public struct KeyStoreEnrolmentRecord: Equatable, Sendable {
    public var user: UInt32
    public var enrolmentID: [UInt8]
    public var epoch: UInt32

    public init(user: UInt32, enrolmentID: [UInt8], epoch: UInt32) {
        self.user = user
        self.enrolmentID = enrolmentID
        self.epoch = epoch
    }
}

public enum KeyStoreReady: Equatable, Sendable {
    /// Keys held and the shared secret computed for this epoch (counted from 1).
    case keyMint(epoch: UInt32)
    /// The record census: how many records, and each foreign one.
    case weaver(records: UInt32, foreign: [KeyStoreForeignRecord])
    case fingerprint(enrolments: [KeyStoreEnrolmentRecord])

    public var role: KeyStoreRole {
        switch self {
        case .keyMint: .keyMint
        case .weaver: .weaver
        case .fingerprint: .fingerprint
        }
    }
}

public enum KeyStoreStatus: Equatable, Sendable {
    case weaverCensus(records: UInt32, foreign: [KeyStoreForeignRecord])
    case authenticatorID(user: UInt32, id: UInt64)

    public var role: KeyStoreRole {
        switch self {
        case .weaverCensus: .weaver
        case .authenticatorID: .fingerprint
        }
    }
}

public struct KeyStorePendingOp: Equatable, Sendable {
    public static let maximumExpiryMilliseconds: UInt32 = 600_000

    public var challenge: UInt64
    /// SHA-256 of the key blob, or a `chip` key id.
    public var keyRef: [UInt8]
    public var user: UInt32
    public var secureIDs: [UInt64]
    /// From the frame's send; at most ten minutes.
    public var expiryMilliseconds: UInt32

    public init(challenge: UInt64, keyRef: [UInt8], user: UInt32, secureIDs: [UInt64], expiryMilliseconds: UInt32) {
        self.challenge = challenge
        self.keyRef = keyRef
        self.user = user
        self.secureIDs = secureIDs
        self.expiryMilliseconds = expiryMilliseconds
    }
}

public struct KeyStoreOpen: Equatable, Sendable {
    public static let sealedSize = 113

    public var sealedSecret: [UInt8]
    public var kind: KeyStoreBindingKind
    public var user: UInt32
    public var bindingID: [UInt8]
    public var challenge: UInt64
    public var keyRef: [UInt8]

    public init(sealedSecret: [UInt8], kind: KeyStoreBindingKind, user: UInt32, bindingID: [UInt8], challenge: UInt64, keyRef: [UInt8]) {
        self.sealedSecret = sealedSecret
        self.kind = kind
        self.user = user
        self.bindingID = bindingID
        self.challenge = challenge
        self.keyRef = keyRef
    }
}

public enum KeyStoreFaceKind: UInt8, Sendable {
    case none = 0
    case bind = 1
    case any = 2
}

public struct KeyStoreChipMake: Equatable, Sendable {
    public var keyID: [UInt8]
    public var face: KeyStoreFaceKind
    public var user: UInt32
    public var bindingID: [UInt8]

    public init(keyID: [UInt8], face: KeyStoreFaceKind, user: UInt32, bindingID: [UInt8]) {
        self.keyID = keyID
        self.face = face
        self.user = user
        self.bindingID = bindingID
    }
}

public struct KeyStoreChipSign: Equatable, Sendable {
    public var keyID: [UInt8]
    public var digest: [UInt8]
    public var challenge: UInt64

    public init(keyID: [UInt8], digest: [UInt8], challenge: UInt64) {
        self.keyID = keyID
        self.digest = digest
        self.challenge = challenge
    }
}

public struct KeyStoreChipAgree: Equatable, Sendable {
    public var keyID: [UInt8]
    public var peerPublicKey: [UInt8]
    public var challenge: UInt64

    public init(keyID: [UInt8], peerPublicKey: [UInt8], challenge: UInt64) {
        self.keyID = keyID
        self.peerPublicKey = peerPublicKey
        self.challenge = challenge
    }
}

public struct KeyStoreWeaverWrite: Equatable, Sendable {
    public var slot: UInt32
    public var key: [UInt8]
    public var value: [UInt8]

    public init(slot: UInt32, key: [UInt8], value: [UInt8]) {
        self.slot = slot
        self.key = key
        self.value = value
    }
}

public struct KeyStoreWeaverRead: Equatable, Sendable {
    public var slot: UInt32
    public var key: [UInt8]
    public var record: [UInt8]

    public init(slot: UInt32, key: [UInt8], record: [UInt8]) {
        self.slot = slot
        self.key = key
        self.record = record
    }
}

public enum KeyStoreRekeyOutcome: Equatable, Sendable {
    case done(replaced: UInt32, skipped: UInt32, lost: UInt32)
    /// A host-side stop: the records already replaced stay replaced.
    case aborted
}

public struct KeyStoreAuth: Equatable, Sendable {
    public var user: UInt32
    public var enrolmentID: [UInt8]
    /// The enrolment's epoch.
    public var epoch: UInt32
    /// The operation id; 0 for a request with no pending operation.
    public var challenge: UInt64

    public init(user: UInt32, enrolmentID: [UInt8], epoch: UInt32, challenge: UInt64) {
        self.user = user
        self.enrolmentID = enrolmentID
        self.epoch = epoch
        self.challenge = challenge
    }
}

public struct KeyStoreEnrolled: Equatable, Sendable {
    public var enrolmentID: [UInt8]
    public var epoch: UInt32
    public var authenticatorID: UInt64

    public init(enrolmentID: [UInt8], epoch: UInt32, authenticatorID: UInt64) {
        self.enrolmentID = enrolmentID
        self.epoch = epoch
        self.authenticatorID = authenticatorID
    }
}

/// The host's assertion that a match happened, for KeyMint to check.
public struct KeyStoreMatch: Equatable, Sendable {
    public var actionID: UInt64
    public var bootID: [UInt8]
    /// KeyMint's shared-secret epoch, counted from 1.
    public var epoch: UInt32
    public var user: UInt32
    public var enrolmentID: [UInt8]
    public var enrolmentEpoch: UInt32
    public var authenticatorID: UInt64
    public var secureID: UInt64
    /// The operation's challenge, 0 when there is none.
    public var challenge: UInt64
    /// Empty when there is no operation.
    public var keyRef: [UInt8]
    public var nonce: [UInt8]
    /// HMAC-SHA256(K_assert, every payload byte before this field).
    public var assertion: [UInt8]

    public init(
        actionID: UInt64, bootID: [UInt8], epoch: UInt32, user: UInt32, enrolmentID: [UInt8],
        enrolmentEpoch: UInt32, authenticatorID: UInt64, secureID: UInt64, challenge: UInt64,
        keyRef: [UInt8], nonce: [UInt8], assertion: [UInt8]
    ) {
        self.actionID = actionID
        self.bootID = bootID
        self.epoch = epoch
        self.user = user
        self.enrolmentID = enrolmentID
        self.enrolmentEpoch = enrolmentEpoch
        self.authenticatorID = authenticatorID
        self.secureID = secureID
        self.challenge = challenge
        self.keyRef = keyRef
        self.nonce = nonce
        self.assertion = assertion
    }
}

public struct KeyStoreResult: Equatable, Sendable {
    public enum Status: UInt8, Sendable {
        case ok = 0
        case failed = 1
        case incorrectKey = 2
        case throttle = 3
        /// A chip key was refused at the cap.
        case cap = 4
        /// KEY_USER_NOT_AUTHENTICATED: no session qualifies.
        case notAuthenticated = 5
        /// KEY_PERMANENTLY_INVALIDATED.
        case invalidated = 6
        /// SECURE_HW_COMMUNICATION_FAILED: nothing is lost, try again.
        case temporary = 7
    }

    public var status: Status
    /// Milliseconds to wait (INCORRECT_KEY, THROTTLE); 0 otherwise.
    public var timeoutMilliseconds: UInt32
    public var body: [UInt8]

    /// A RESULT on the fingerprint port answers an AUTH or an ENROLL, and only
    /// three statuses travel there: FAILED (a finger that did not match: an AUTH
    /// stays open, an ENROLL ends), THROTTLE (an iOS lockout) and TEMPORARY. A
    /// match and an enrolment have frames of their own.
    public static let onFingerprintPort: Set<Status> = [.failed, .throttle, .temporary]

    public init(status: Status, timeoutMilliseconds: UInt32 = 0, body: [UInt8] = []) {
        self.status = status
        self.timeoutMilliseconds = timeoutMilliseconds
        self.body = body
    }
}

// MARK: - Frames

public enum KeyStoreFrame: Equatable, Sendable {
    case bootstrap(KeyStoreBootstrap)
    case bootstrapAck
    case nonce([UInt8])
    case hello(KeyStoreHello)
    case welcome(KeyStoreWelcome)
    case deliver(KeyStoreDelivery)
    /// From the guest, acknowledges a DELIVER; from the host, a READY.
    case ack
    case ready(KeyStoreReady)
    case epoch(UInt32)
    case locked
    case bindings([KeyStoreBinding])
    case pendingOp(KeyStorePendingOp)
    case opEnd(challenge: UInt64)
    case open(KeyStoreOpen)
    case chipMake(KeyStoreChipMake)
    case chipSign(KeyStoreChipSign)
    case chipAgree(KeyStoreChipAgree)
    case weaverWrite(KeyStoreWeaverWrite)
    case weaverRead(KeyStoreWeaverRead)
    case rekeyBegin(pinKeyID: [UInt8])
    case rekeyRecord([UInt8])
    /// One of the three answers to a REKEY_RECORD, echoing its request id.
    case rekeyReplace([UInt8])
    case rekeySkip
    case rekeyLost
    case rekeyDone(KeyStoreRekeyOutcome)
    case auth(KeyStoreAuth)
    case enroll(user: UInt32, secureID: UInt64)
    /// Names the request id of the AUTH or ENROLL it cancels.
    case cancel(request: UInt32)
    case match(KeyStoreMatch)
    case enrolled(KeyStoreEnrolled)
    case invalidated(KeyStoreEnrolmentRecord)
    case remove(KeyStoreEnrolmentRecord)
    case status(KeyStoreStatus)
    case result(KeyStoreResult)

    public var type: KeyStoreFrameType {
        switch self {
        case .bootstrap: .bootstrap
        case .bootstrapAck: .bootstrapAck
        case .nonce: .nonce
        case .hello: .hello
        case .welcome: .welcome
        case .deliver: .deliver
        case .ack: .ack
        case .ready: .ready
        case .epoch: .epoch
        case .locked: .locked
        case .bindings: .bindings
        case .pendingOp: .pendingOp
        case .opEnd: .opEnd
        case .open: .open
        case .chipMake: .chipMake
        case .chipSign: .chipSign
        case .chipAgree: .chipAgree
        case .weaverWrite: .weaverWrite
        case .weaverRead: .weaverRead
        case .rekeyBegin: .rekeyBegin
        case .rekeyRecord: .rekeyRecord
        case .rekeyReplace: .rekeyReplace
        case .rekeySkip: .rekeySkip
        case .rekeyLost: .rekeyLost
        case .rekeyDone: .rekeyDone
        case .auth: .auth
        case .enroll: .enroll
        case .cancel: .cancel
        case .match: .match
        case .enrolled: .enrolled
        case .invalidated: .invalidated
        case .remove: .remove
        case .status: .status
        case .result: .result
        }
    }
}

public struct KeyStoreMessage: Equatable, Sendable {
    public var requestID: UInt32
    public var frame: KeyStoreFrame

    public init(requestID: UInt32, frame: KeyStoreFrame) {
        self.requestID = requestID
        self.frame = frame
    }
}

// MARK: - Codec

public enum KeyStoreCodec {
    /// The frame as it goes on the wire. A field that does not fit its
    /// layout (a fixed field of the wrong size, a list over its limit, an
    /// epoch of 0) is an error, so an encoded frame always decodes. No rule
    /// that depends on the port is checked here, so a sender goes through
    /// `encode(_:requestID:on:)`, which is the only public way.
    static func encode(_ frame: KeyStoreFrame, requestID: UInt32) throws -> [UInt8] {
        var payload = KeyStoreWriter()
        try frame.writePayload(&payload)
        // No layout allows a payload over the header's maximum: the largest frame
        // is a DELIVER or a census of 256 entries (a test holds every largest frame to it).
        var bytes = KeyStoreWire.magic
        bytes.append(KeyStoreWire.version)
        bytes.append(frame.type.rawValue)
        bytes.append(contentsOf: [0, 0])
        bytes.append(contentsOf: littleEndian(requestID))
        bytes.append(contentsOf: littleEndian(UInt32(payload.bytes.count)))
        return bytes + payload.bytes
    }

    /// The frame as it goes on `port`: `encode`, after the one rule that
    /// depends on the port (a RESULT on 703 carries FAILED, THROTTLE or TEMPORARY).
    public static func encode(_ frame: KeyStoreFrame, requestID: UInt32, on port: UInt16) throws -> [UInt8] {
        try checkResultStatus(frame, on: port)
        return try encode(frame, requestID: requestID)
    }

    private static func checkResultStatus(_ frame: KeyStoreFrame, on port: UInt16) throws {
        if case .result(let result) = frame, port == KeyStoreRole.fingerprint.port,
           !KeyStoreResult.onFingerprintPort.contains(result.status) {
            throw KeyStoreWireError.badField("status")
        }
    }

    /// The frame header's checks, as soon as its 16 bytes are there.
    static func parseHeader(_ bytes: ArraySlice<UInt8>) throws -> (type: KeyStoreFrameType, requestID: UInt32, length: Int) {
        let start = bytes.startIndex
        guard bytes.count >= KeyStoreWire.headerSize else { throw KeyStoreWireError.badSize }
        guard Array(bytes[start ..< start + 4]) == KeyStoreWire.magic else { throw KeyStoreWireError.badMagic }
        guard bytes[start + 4] == KeyStoreWire.version else { throw KeyStoreWireError.badVersion(bytes[start + 4]) }
        guard bytes[start + 6] == 0, bytes[start + 7] == 0 else { throw KeyStoreWireError.reservedNotZero }
        guard let type = KeyStoreFrameType(rawValue: bytes[start + 5]) else {
            throw KeyStoreWireError.unknownType(bytes[start + 5])
        }
        let requestID = readUInt32(bytes, at: start + 8)
        let length = Int(readUInt32(bytes, at: start + 12))
        guard length <= KeyStoreWire.maximumPayload else { throw KeyStoreWireError.badSize }
        return (type, requestID, length)
    }

    /// One whole frame, as `sender` sent it on `port`.
    public static func decode(_ bytes: [UInt8], from sender: KeyStoreSender, on port: UInt16) throws -> KeyStoreMessage {
        let header = try parseHeader(bytes[...])
        guard bytes.count == KeyStoreWire.headerSize + header.length else { throw KeyStoreWireError.badSize }
        return try decodePayload(
            Array(bytes[KeyStoreWire.headerSize...]), type: header.type, requestID: header.requestID,
            from: sender, on: port)
    }

    static func decodePayload(
        _ payload: [UInt8], type: KeyStoreFrameType, requestID: UInt32, from sender: KeyStoreSender, on port: UInt16
    ) throws -> KeyStoreMessage {
        guard let route = type.routes.first(where: { $0.sender == sender }) else {
            throw KeyStoreWireError.wrongSender(type)
        }
        guard route.ports.contains(port) else { throw KeyStoreWireError.wrongPort(type, port) }
        var reader = KeyStoreReader(payload)
        let frame = try KeyStoreFrame.read(type, &reader)
        try reader.finish()
        try checkResultStatus(frame, on: port)
        if let role = frame.namedRole, role.port != port { throw KeyStoreWireError.wrongRole(type) }
        return KeyStoreMessage(requestID: requestID, frame: frame)
    }
}

/// Reads frames from a byte stream. The first error ends it for good: the
/// connection is closed, since nothing after a malformed frame can be trusted.
public struct KeyStoreFrameReader: Sendable {
    public let sender: KeyStoreSender
    public let port: UInt16
    private var buffer: [UInt8] = []
    private var failure: KeyStoreWireError?

    public init(sender: KeyStoreSender, port: UInt16) {
        self.sender = sender
        self.port = port
    }

    /// Bytes received and not yet part of a returned frame.
    public var bufferedCount: Int { buffer.count }

    public mutating func append(_ bytes: [UInt8]) {
        guard failure == nil else { return }
        buffer.append(contentsOf: bytes)
    }

    /// The next whole frame, or nil when more bytes are needed. A header that
    /// breaks a rule is refused as soon as its 16 bytes are in, without waiting
    /// for the payload it announces.
    public mutating func next() throws -> KeyStoreMessage? {
        if let failure { throw failure }
        guard buffer.count >= KeyStoreWire.headerSize else { return nil }
        do {
            let header = try KeyStoreCodec.parseHeader(buffer[...])
            let total = KeyStoreWire.headerSize + header.length
            guard buffer.count >= total else { return nil }
            let payload = Array(buffer[KeyStoreWire.headerSize ..< total])
            let message = try KeyStoreCodec.decodePayload(
                payload, type: header.type, requestID: header.requestID, from: sender, on: port)
            buffer.removeFirst(total)
            return message
        } catch let error as KeyStoreWireError {
            failure = error
            buffer.removeAll()
            throw error
        }
    }
}

// MARK: - The proofs

public enum KeyStoreProof {
    public static let helloLabel: [UInt8] = Array("kernarium ks hello v1".utf8)

    /// What a HELLO's proof covers: the label, the role, the port (2 bytes
    /// little endian), the boot id and the host's nonce.
    public static func helloInput(role: KeyStoreRole, bootID: [UInt8], nonce: [UInt8]) -> [UInt8] {
        helloLabel + [role.rawValue] + littleEndian(role.port) + bootID + nonce
    }

    public static func hello(token: [UInt8], role: KeyStoreRole, bootID: [UInt8], nonce: [UInt8]) -> [UInt8] {
        let mac = HMAC<SHA256>.authenticationCode(
            for: helloInput(role: role, bootID: bootID, nonce: nonce), using: SymmetricKey(data: token))
        return Array(mac)
    }

    /// The check the host makes on a HELLO, in constant time.
    public static func verifyHello(token: [UInt8], hello: KeyStoreHello, nonce: [UInt8]) -> Bool {
        HMAC<SHA256>.isValidAuthenticationCode(
            hello.proof, authenticating: helloInput(role: hello.role, bootID: hello.bootID, nonce: nonce),
            using: SymmetricKey(data: token))
    }
}

extension KeyStoreMatch {
    /// The bytes the assertion covers: the MATCH payload before its last field.
    func assertionInput() throws -> [UInt8] {
        var writer = KeyStoreWriter()
        try writePayloadBeforeAssertion(&writer)
        return writer.bytes
    }

    /// The assertion for these fields under K_assert.
    public func assertion(key: [UInt8]) throws -> [UInt8] {
        Array(HMAC<SHA256>.authenticationCode(for: try assertionInput(), using: SymmetricKey(data: key)))
    }

    /// KeyMint's check of a MATCH, in constant time.
    public func isAuthentic(key: [UInt8]) -> Bool {
        guard let input = try? assertionInput() else { return false }
        return HMAC<SHA256>.isValidAuthenticationCode(assertion, authenticating: input, using: SymmetricKey(data: key))
    }

    /// The MATCH with its assertion set under K_assert.
    public func signed(key: [UInt8]) throws -> KeyStoreMatch {
        var signed = self
        signed.assertion = try assertion(key: key)
        return signed
    }
}

// MARK: - Bytes in and out

func littleEndian<T: FixedWidthInteger>(_ value: T) -> [UInt8] {
    (0 ..< T.bitWidth / 8).map { UInt8(truncatingIfNeeded: value >> ($0 * 8)) }
}

func readUInt32(_ bytes: ArraySlice<UInt8>, at index: Int) -> UInt32 {
    (0 ..< 4).reduce(0) { $0 | UInt32(bytes[index + $1]) << ($1 * 8) }
}

struct KeyStoreWriter {
    private(set) var bytes: [UInt8] = []

    mutating func u8(_ value: UInt8) { bytes.append(value) }
    mutating func u16(_ value: UInt16) { bytes += littleEndian(value) }
    mutating func u32(_ value: UInt32) { bytes += littleEndian(value) }
    mutating func u64(_ value: UInt64) { bytes += littleEndian(value) }

    mutating func fixed(_ value: [UInt8], _ count: Int, _ field: String) throws {
        guard value.count == count else { throw KeyStoreWireError.badField(field) }
        bytes += value
    }

    mutating func bytes8(_ value: [UInt8], _ range: ClosedRange<Int>, _ field: String) throws {
        guard range.contains(value.count), value.count <= 0xff else { throw KeyStoreWireError.badField(field) }
        u8(UInt8(value.count))
        bytes += value
    }

    mutating func bytes16(_ value: [UInt8], _ range: ClosedRange<Int>, _ field: String) throws {
        guard range.contains(value.count), value.count <= 0xffff else { throw KeyStoreWireError.badField(field) }
        u16(UInt16(value.count))
        bytes += value
    }

    mutating func count16(_ count: Int, _ range: ClosedRange<Int>, _ field: String) throws {
        guard range.contains(count) else { throw KeyStoreWireError.badField(field) }
        u16(UInt16(count))
    }

    mutating func count8(_ count: Int, _ range: ClosedRange<Int>, _ field: String) throws {
        guard range.contains(count) else { throw KeyStoreWireError.badField(field) }
        u8(UInt8(count))
    }
}

struct KeyStoreReader {
    private let bytes: [UInt8]
    private var offset = 0

    init(_ bytes: [UInt8]) { self.bytes = bytes }

    private mutating func take(_ count: Int, _ field: String) throws -> ArraySlice<UInt8> {
        guard count >= 0, bytes.count - offset >= count else { throw KeyStoreWireError.badField(field) }
        defer { offset += count }
        return bytes[offset ..< offset + count]
    }

    mutating func u8(_ field: String) throws -> UInt8 { try take(1, field).first! }

    mutating func u16(_ field: String) throws -> UInt16 {
        let slice = try take(2, field)
        return slice.enumerated().reduce(0) { $0 | UInt16($1.element) << ($1.offset * 8) }
    }

    mutating func u32(_ field: String) throws -> UInt32 {
        let slice = try take(4, field)
        return slice.enumerated().reduce(0) { $0 | UInt32($1.element) << ($1.offset * 8) }
    }

    mutating func u64(_ field: String) throws -> UInt64 {
        let slice = try take(8, field)
        return slice.enumerated().reduce(0) { $0 | UInt64($1.element) << ($1.offset * 8) }
    }

    mutating func fixed(_ count: Int, _ field: String) throws -> [UInt8] { Array(try take(count, field)) }

    mutating func bytes8(_ range: ClosedRange<Int>, _ field: String) throws -> [UInt8] {
        let count = Int(try u8(field))
        guard range.contains(count) else { throw KeyStoreWireError.badField(field) }
        return Array(try take(count, field))
    }

    mutating func bytes16(_ range: ClosedRange<Int>, _ field: String) throws -> [UInt8] {
        let count = Int(try u16(field))
        guard range.contains(count) else { throw KeyStoreWireError.badField(field) }
        return Array(try take(count, field))
    }

    mutating func count16(_ range: ClosedRange<Int>, _ field: String) throws -> Int {
        let count = Int(try u16(field))
        guard range.contains(count) else { throw KeyStoreWireError.badField(field) }
        return count
    }

    mutating func count8(_ range: ClosedRange<Int>, _ field: String) throws -> Int {
        let count = Int(try u8(field))
        guard range.contains(count) else { throw KeyStoreWireError.badField(field) }
        return count
    }

    mutating func finish() throws {
        guard offset == bytes.count else { throw KeyStoreWireError.badField("trailing") }
    }
}

// MARK: - Layouts (the fixture's `layout` lines, in code)

private enum Limit {
    static let bindings = 256
    static let foreign = 256
    static let enrolments = 64
    static let secureIDs = 16
    static let refMaximum = 32
    static let record = KeyStoreWeaverRecord.maximumSize
}

extension KeyStoreBinding {
    fileprivate func write(_ w: inout KeyStoreWriter) throws {
        w.u8(kind.rawValue)
        w.u32(user)
        try w.fixed(bindingID, 16, "binding")
        w.u64(identifier)
    }

    fileprivate static func read(_ r: inout KeyStoreReader) throws -> KeyStoreBinding {
        guard let kind = KeyStoreBindingKind(rawValue: try r.u8("kind")) else { throw KeyStoreWireError.badField("kind") }
        return KeyStoreBinding(
            kind: kind, user: try r.u32("user"), bindingID: try r.fixed(16, "binding"), identifier: try r.u64("identifier"))
    }
}

extension KeyStoreForeignRecord {
    fileprivate func write(_ w: inout KeyStoreWriter) throws {
        w.u32(slot)
        try w.fixed(sha256, 32, "sha")
    }

    fileprivate static func read(_ r: inout KeyStoreReader) throws -> KeyStoreForeignRecord {
        KeyStoreForeignRecord(slot: try r.u32("slot"), sha256: try r.fixed(32, "sha"))
    }
}

extension KeyStoreEnrolmentRecord {
    fileprivate func write(_ w: inout KeyStoreWriter) throws {
        w.u32(user)
        try w.fixed(enrolmentID, 16, "enrolment")
        w.u32(epoch)
    }

    fileprivate static func read(_ r: inout KeyStoreReader) throws -> KeyStoreEnrolmentRecord {
        KeyStoreEnrolmentRecord(user: try r.u32("user"), enrolmentID: try r.fixed(16, "enrolment"), epoch: try r.u32("epoch"))
    }
}

extension KeyStoreMatch {
    fileprivate func writePayloadBeforeAssertion(_ w: inout KeyStoreWriter) throws {
        guard epoch >= 1 else { throw KeyStoreWireError.badField("epoch") }
        w.u64(actionID)
        try w.fixed(bootID, 16, "boot")
        w.u32(epoch)
        w.u32(user)
        try w.fixed(enrolmentID, 16, "enrolment")
        w.u32(enrolmentEpoch)
        w.u64(authenticatorID)
        w.u64(secureID)
        w.u64(challenge)
        try w.bytes8(keyRef, 0 ... Limit.refMaximum, "ref")
        try w.fixed(nonce, 16, "nonce")
    }
}

extension KeyStoreFrame {
    /// The role a frame names in its payload, if it names one.
    fileprivate var namedRole: KeyStoreRole? {
        switch self {
        case .hello(let hello): hello.role
        case .ready(let ready): ready.role
        case .status(let status): status.role
        default: nil
        }
    }

    fileprivate func writePayload(_ w: inout KeyStoreWriter) throws {
        switch self {
        case .bootstrap(let b):
            try w.fixed(b.bootID, 16, "boot")
            try w.fixed(b.tokens.keyMint, 32, "km")
            try w.fixed(b.tokens.weaver, 32, "wv")
            try w.fixed(b.tokens.fingerprint, 32, "fp")
        case .bootstrapAck, .ack, .locked, .rekeySkip, .rekeyLost:
            break
        case .nonce(let nonce):
            try w.fixed(nonce, 16, "nonce")
        case .hello(let h):
            w.u8(h.role.rawValue)
            try w.fixed(h.bootID, 16, "boot")
            try w.fixed(h.proof, 32, "proof")
        case .welcome(let v):
            try w.fixed(v.storeTag, 8, "tag")
            w.u32(v.generation)
            w.u32(v.epoch)
            w.u32(v.flags)
            try w.fixed(v.pinKeyID, 16, "pin")
        case .deliver(let d):
            try w.fixed(d.storeTag, 8, "tag")
            w.u32(d.generation)
            try w.fixed(d.root, 32, "root")
            try w.fixed(d.assertionKey, 32, "assert")
            w.u32(d.classCBranch ? 1 : 0)
            try w.count16(d.bindings.count, 0 ... Limit.bindings, "bindings")
            for binding in d.bindings { try binding.write(&w) }
        case .ready(let ready):
            w.u8(ready.role.rawValue)
            switch ready {
            case .keyMint(let epoch):
                guard epoch >= 1 else { throw KeyStoreWireError.badField("epoch") }
                w.u32(epoch)
            case .weaver(let records, let foreign):
                w.u32(records)
                try w.count16(foreign.count, 0 ... Limit.foreign, "foreign")
                for record in foreign { try record.write(&w) }
            case .fingerprint(let enrolments):
                try w.count16(enrolments.count, 0 ... Limit.enrolments, "enrolments")
                for enrolment in enrolments { try enrolment.write(&w) }
            }
        case .epoch(let count):
            guard count >= 1 else { throw KeyStoreWireError.badField("count") }
            w.u32(count)
        case .bindings(let bindings):
            try w.count16(bindings.count, 0 ... Limit.bindings, "bindings")
            for binding in bindings { try binding.write(&w) }
        case .pendingOp(let p):
            w.u64(p.challenge)
            try w.bytes8(p.keyRef, 1 ... Limit.refMaximum, "ref")
            w.u32(p.user)
            try w.count8(p.secureIDs.count, 1 ... Limit.secureIDs, "secure")
            for id in p.secureIDs { w.u64(id) }
            guard p.expiryMilliseconds <= KeyStorePendingOp.maximumExpiryMilliseconds else {
                throw KeyStoreWireError.badField("expiry")
            }
            w.u32(p.expiryMilliseconds)
        case .opEnd(let challenge):
            w.u64(challenge)
        case .open(let o):
            try w.bytes16(o.sealedSecret, KeyStoreOpen.sealedSize ... KeyStoreOpen.sealedSize, "sealed")
            w.u8(o.kind.rawValue)
            w.u32(o.user)
            try w.fixed(o.bindingID, 16, "binding")
            w.u64(o.challenge)
            try w.bytes8(o.keyRef, 1 ... Limit.refMaximum, "ref")
        case .chipMake(let c):
            try w.fixed(c.keyID, 16, "key")
            w.u8(c.face.rawValue)
            w.u32(c.user)
            try w.fixed(c.bindingID, 16, "binding")
        case .chipSign(let c):
            try w.fixed(c.keyID, 16, "key")
            try w.fixed(c.digest, 32, "digest")
            w.u64(c.challenge)
        case .chipAgree(let c):
            try w.fixed(c.keyID, 16, "key")
            try w.bytes16(c.peerPublicKey, 1 ... 256, "peer")
            w.u64(c.challenge)
        case .weaverWrite(let v):
            w.u32(v.slot)
            try w.bytes8(v.key, 1 ... 255, "key")
            try w.bytes8(v.value, 1 ... 255, "value")
        case .weaverRead(let v):
            w.u32(v.slot)
            try w.bytes8(v.key, 1 ... 255, "key")
            try w.bytes16(v.record, 1 ... Limit.record, "record")
        case .rekeyBegin(let pin):
            try w.fixed(pin, 16, "pin")
        case .rekeyRecord(let record), .rekeyReplace(let record):
            try w.bytes16(record, 1 ... Limit.record, "record")
        case .rekeyDone(let outcome):
            switch outcome {
            case .done(let replaced, let skipped, let lost):
                w.u8(0)
                w.u32(replaced)
                w.u32(skipped)
                w.u32(lost)
            case .aborted:
                w.u8(1)
            }
        case .auth(let a):
            w.u32(a.user)
            try w.fixed(a.enrolmentID, 16, "enrolment")
            w.u32(a.epoch)
            w.u64(a.challenge)
        case .enroll(let user, let secureID):
            w.u32(user)
            w.u64(secureID)
        case .cancel(let request):
            w.u32(request)
        case .match(let m):
            try m.writePayloadBeforeAssertion(&w)
            try w.fixed(m.assertion, 32, "assertion")
        case .enrolled(let e):
            try w.fixed(e.enrolmentID, 16, "enrolment")
            w.u32(e.epoch)
            w.u64(e.authenticatorID)
        case .invalidated(let record), .remove(let record):
            try record.write(&w)
        case .status(let status):
            w.u8(status.role.rawValue)
            switch status {
            case .weaverCensus(let records, let foreign):
                w.u8(1)
                w.u32(records)
                try w.count16(foreign.count, 0 ... Limit.foreign, "foreign")
                for record in foreign { try record.write(&w) }
            case .authenticatorID(let user, let id):
                w.u8(2)
                w.u32(user)
                w.u64(id)
            }
        case .result(let r):
            w.u8(r.status.rawValue)
            w.u32(r.timeoutMilliseconds)
            try w.bytes16(r.body, 0 ... Limit.record, "body")
        }
    }

    fileprivate static func read(_ type: KeyStoreFrameType, _ r: inout KeyStoreReader) throws -> KeyStoreFrame {
        switch type {
        case .bootstrap:
            return .bootstrap(KeyStoreBootstrap(
                bootID: try r.fixed(16, "boot"),
                tokens: KeyStoreTokens(
                    keyMint: try r.fixed(32, "km"), weaver: try r.fixed(32, "wv"), fingerprint: try r.fixed(32, "fp"))))
        case .bootstrapAck: return .bootstrapAck
        case .ack: return .ack
        case .locked: return .locked
        case .rekeySkip: return .rekeySkip
        case .rekeyLost: return .rekeyLost
        case .nonce:
            return .nonce(try r.fixed(16, "nonce"))
        case .hello:
            guard let role = KeyStoreRole(rawValue: try r.u8("role")) else { throw KeyStoreWireError.badField("role") }
            return .hello(KeyStoreHello(role: role, bootID: try r.fixed(16, "boot"), proof: try r.fixed(32, "proof")))
        case .welcome:
            return .welcome(KeyStoreWelcome(
                storeTag: try r.fixed(8, "tag"), generation: try r.u32("generation"), epoch: try r.u32("epoch"),
                flags: try r.u32("flags"), pinKeyID: try r.fixed(16, "pin")))
        case .deliver:
            let storeTag = try r.fixed(8, "tag")
            let generation = try r.u32("generation")
            let root = try r.fixed(32, "root")
            let assertionKey = try r.fixed(32, "assert")
            let flags = try r.u32("flags")
            guard flags <= 1 else { throw KeyStoreWireError.badField("flags") }
            let count = try r.count16(0 ... Limit.bindings, "bindings")
            return .deliver(KeyStoreDelivery(
                storeTag: storeTag, generation: generation, root: root, assertionKey: assertionKey, classCBranch: flags == 1,
                bindings: try (0 ..< count).map { _ in try KeyStoreBinding.read(&r) }))
        case .ready:
            guard let role = KeyStoreRole(rawValue: try r.u8("role")) else { throw KeyStoreWireError.badField("role") }
            switch role {
            case .keyMint:
                let epoch = try r.u32("epoch")
                guard epoch >= 1 else { throw KeyStoreWireError.badField("epoch") }
                return .ready(.keyMint(epoch: epoch))
            case .weaver:
                let records = try r.u32("records")
                let count = try r.count16(0 ... Limit.foreign, "foreign")
                return .ready(.weaver(records: records, foreign: try (0 ..< count).map { _ in try KeyStoreForeignRecord.read(&r) }))
            case .fingerprint:
                let count = try r.count16(0 ... Limit.enrolments, "enrolments")
                return .ready(.fingerprint(enrolments: try (0 ..< count).map { _ in try KeyStoreEnrolmentRecord.read(&r) }))
            }
        case .epoch:
            let count = try r.u32("count")
            guard count >= 1 else { throw KeyStoreWireError.badField("count") }
            return .epoch(count)
        case .bindings:
            let count = try r.count16(0 ... Limit.bindings, "bindings")
            return .bindings(try (0 ..< count).map { _ in try KeyStoreBinding.read(&r) })
        case .pendingOp:
            let challenge = try r.u64("challenge")
            let keyRef = try r.bytes8(1 ... Limit.refMaximum, "ref")
            let user = try r.u32("user")
            let count = try r.count8(1 ... Limit.secureIDs, "secure")
            let secureIDs = try (0 ..< count).map { _ in try r.u64("id") }
            let expiry = try r.u32("expiry")
            guard expiry <= KeyStorePendingOp.maximumExpiryMilliseconds else { throw KeyStoreWireError.badField("expiry") }
            return .pendingOp(KeyStorePendingOp(
                challenge: challenge, keyRef: keyRef, user: user, secureIDs: secureIDs, expiryMilliseconds: expiry))
        case .opEnd:
            return .opEnd(challenge: try r.u64("challenge"))
        case .open:
            let sealed = try r.bytes16(KeyStoreOpen.sealedSize ... KeyStoreOpen.sealedSize, "sealed")
            guard let kind = KeyStoreBindingKind(rawValue: try r.u8("kind")) else { throw KeyStoreWireError.badField("kind") }
            return .open(KeyStoreOpen(
                sealedSecret: sealed, kind: kind, user: try r.u32("user"), bindingID: try r.fixed(16, "binding"),
                challenge: try r.u64("challenge"), keyRef: try r.bytes8(1 ... Limit.refMaximum, "ref")))
        case .chipMake:
            let key = try r.fixed(16, "key")
            guard let face = KeyStoreFaceKind(rawValue: try r.u8("face")) else { throw KeyStoreWireError.badField("face") }
            return .chipMake(KeyStoreChipMake(keyID: key, face: face, user: try r.u32("user"), bindingID: try r.fixed(16, "binding")))
        case .chipSign:
            return .chipSign(KeyStoreChipSign(
                keyID: try r.fixed(16, "key"), digest: try r.fixed(32, "digest"), challenge: try r.u64("challenge")))
        case .chipAgree:
            return .chipAgree(KeyStoreChipAgree(
                keyID: try r.fixed(16, "key"), peerPublicKey: try r.bytes16(1 ... 256, "peer"), challenge: try r.u64("challenge")))
        case .weaverWrite:
            return .weaverWrite(KeyStoreWeaverWrite(
                slot: try r.u32("slot"), key: try r.bytes8(1 ... 255, "key"), value: try r.bytes8(1 ... 255, "value")))
        case .weaverRead:
            return .weaverRead(KeyStoreWeaverRead(
                slot: try r.u32("slot"), key: try r.bytes8(1 ... 255, "key"), record: try r.bytes16(1 ... Limit.record, "record")))
        case .rekeyBegin:
            return .rekeyBegin(pinKeyID: try r.fixed(16, "pin"))
        case .rekeyRecord:
            return .rekeyRecord(try r.bytes16(1 ... Limit.record, "record"))
        case .rekeyReplace:
            return .rekeyReplace(try r.bytes16(1 ... Limit.record, "record"))
        case .rekeyDone:
            switch try r.u8("outcome") {
            case 0: return .rekeyDone(.done(replaced: try r.u32("replaced"), skipped: try r.u32("skipped"), lost: try r.u32("lost")))
            case 1: return .rekeyDone(.aborted)
            default: throw KeyStoreWireError.badField("outcome")
            }
        case .auth:
            return .auth(KeyStoreAuth(
                user: try r.u32("user"), enrolmentID: try r.fixed(16, "enrolment"), epoch: try r.u32("epoch"),
                challenge: try r.u64("challenge")))
        case .enroll:
            return .enroll(user: try r.u32("user"), secureID: try r.u64("secure"))
        case .cancel:
            return .cancel(request: try r.u32("request"))
        case .match:
            let actionID = try r.u64("action")
            let bootID = try r.fixed(16, "boot")
            let epoch = try r.u32("epoch")
            guard epoch >= 1 else { throw KeyStoreWireError.badField("epoch") }
            return .match(KeyStoreMatch(
                actionID: actionID, bootID: bootID, epoch: epoch, user: try r.u32("user"),
                enrolmentID: try r.fixed(16, "enrolment"), enrolmentEpoch: try r.u32("enrolment_epoch"),
                authenticatorID: try r.u64("authenticator"), secureID: try r.u64("secure"),
                challenge: try r.u64("challenge"), keyRef: try r.bytes8(0 ... Limit.refMaximum, "ref"),
                nonce: try r.fixed(16, "nonce"), assertion: try r.fixed(32, "assertion")))
        case .enrolled:
            return .enrolled(KeyStoreEnrolled(
                enrolmentID: try r.fixed(16, "enrolment"), epoch: try r.u32("epoch"), authenticatorID: try r.u64("authenticator")))
        case .invalidated:
            return .invalidated(try KeyStoreEnrolmentRecord.read(&r))
        case .remove:
            return .remove(try KeyStoreEnrolmentRecord.read(&r))
        case .status:
            guard let role = KeyStoreRole(rawValue: try r.u8("role")) else { throw KeyStoreWireError.badField("role") }
            let kind = try r.u8("kind")
            switch (role, kind) {
            case (.weaver, 1):
                let records = try r.u32("records")
                let count = try r.count16(0 ... Limit.foreign, "foreign")
                return .status(.weaverCensus(records: records, foreign: try (0 ..< count).map { _ in try KeyStoreForeignRecord.read(&r) }))
            case (.fingerprint, 2):
                return .status(.authenticatorID(user: try r.u32("user"), id: try r.u64("authenticator")))
            default:
                throw KeyStoreWireError.badField("kind")
            }
        case .result:
            guard let status = KeyStoreResult.Status(rawValue: try r.u8("status")) else {
                throw KeyStoreWireError.badField("status")
            }
            return .result(KeyStoreResult(
                status: status, timeoutMilliseconds: try r.u32("timeout"), body: try r.bytes16(0 ... Limit.record, "body")))
        }
    }
}
