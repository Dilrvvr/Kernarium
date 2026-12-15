// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The key store stream's time bounds. A time is seconds on the
/// caller's monotonic clock; the rules below hold no clock of their own.
public enum KeyStoreTiming {
    /// KeyMint's ACK and READY, and the Weaver HAL's READY, are due this long
    /// after BOOTSTRAP_ACK, in guest running time.
    public static let halDeadline: TimeInterval = 60
    /// A key-store boot with no BOOTSTRAP_ACK this long after it started stops with T15.
    public static let bootstrapAcknowledgement: TimeInterval = 600
    /// KeyMint's READY for an epoch, from the DELIVER or EPOCH.
    public static let keyMintReady: TimeInterval = 30
    /// keystore2's ready property, from the later of the DELIVER or EPOCH and
    /// the boot's first adb connection.
    public static let property: TimeInterval = 30
    /// The HAL releases a record's hold this long after the REKEY_RECORD.
    public static let rekeyAnswerHold: TimeInterval = 5
    /// A re-key run ends at the latest this long after the code entry.
    public static let rekeyRun: TimeInterval = 600
    /// The third restart of one role within this window is a crash loop.
    public static let crashLoopWindow: TimeInterval = 300
    public static let crashLoopRestarts = 3
}

/// `keystore.kernarium.ready=<boot id>:<epoch>`, which keystore2 sets once its
/// store marker check passes and its first KeyMint call of the epoch succeeds.
public struct KeyStoreReadyProperty: Equatable, Sendable {
    public static let name = "keystore.kernarium.ready"

    public var bootID: [UInt8]
    public var epoch: UInt32

    public init(bootID: [UInt8], epoch: UInt32) {
        self.bootID = bootID
        self.epoch = epoch
    }

    /// The value, with the boot id as 32 lowercase hex digits.
    public var value: String {
        bootID.map { String(format: "%02x", $0) }.joined() + ":" + String(epoch)
    }

    /// Reads a value. Anything but 32 lowercase hex digits, a colon and a
    /// plain decimal epoch of 1 or more (no sign, no leading zero) is nil. The
    /// whole boot id field is checked as bytes before any of it is read as a
    /// character, so a multibyte character in it is refused, not stepped over.
    public init?(value: String) {
        let parts = value.split(separator: ":", omittingEmptySubsequences: false)
        guard parts.count == 2, parts[0].utf8.count == 32, !parts[1].isEmpty, parts[1].utf8.count <= 10,
              parts[1].utf8.allSatisfy({ $0 >= 0x30 && $0 <= 0x39 }), parts[1].first != "0",
              let epoch = UInt32(parts[1]) else { return nil }
        func digit(_ byte: UInt8) -> UInt8? {
            switch byte {
            case 0x30 ... 0x39: byte - 0x30
            case 0x61 ... 0x66: byte - 0x61 + 10
            default: nil
            }
        }
        let digits = parts[0].utf8.map(digit)
        guard digits.allSatisfy({ $0 != nil }) else { return nil }
        let nibbles = digits.compactMap { $0 }
        self.init(bootID: stride(from: 0, to: 32, by: 2).map { nibbles[$0] << 4 | nibbles[$0 + 1] }, epoch: epoch)
    }
}

/// Readiness after a DELIVER or an EPOCH, on two clocks (r6, N3): KeyMint's
/// READY within 30 s of the DELIVER or EPOCH, and keystore2's property within
/// 30 s of the later of that and the boot's first adb connection, so that
/// property's clock never runs while adb cannot answer. A boot whose adb never
/// connects is the application's boot-failure path, not a key-store stop.
public struct KeyStoreReadiness: Equatable, Sendable {
    public enum Failure: Equatable, Sendable {
        case keyMintNotReady
        case propertyNotSet
    }

    public enum Outcome: Equatable, Sendable {
        case waiting
        case ready
        case failed(Failure)
    }

    public let bootID: [UInt8]
    private var startedAt: TimeInterval?
    private var firstAdbAt: TimeInterval?
    /// The epoch the check waits for: the EPOCH's count; unknown after a DELIVER until READY says.
    private var target: UInt32?
    private var readyEpoch: UInt32?
    private var propertyEpoch: UInt32?

    public init(bootID: [UInt8]) {
        self.bootID = bootID
    }

    /// The DELIVER (also a re-delivery after a HAL restart): both checks start over.
    public mutating func delivered(at time: TimeInterval) {
        startedAt = time
        target = nil
        readyEpoch = nil
        propertyEpoch = nil
    }

    /// KeyMint's EPOCH: the earlier epoch's matches are gone and both checks start over for `count`.
    public mutating func epochCounted(_ count: UInt32, at time: TimeInterval) {
        startedAt = time
        target = count
        readyEpoch = nil
        propertyEpoch = nil
    }

    /// The boot's first adb connection; later connections change nothing.
    public mutating func adbConnected(at time: TimeInterval) {
        if firstAdbAt == nil { firstAdbAt = time }
    }

    /// KeyMint's READY. One for another epoch than the one awaited is stale and dropped.
    public mutating func keyMintReady(epoch: UInt32) {
        guard startedAt != nil, target == nil || target == epoch else { return }
        target = epoch
        readyEpoch = epoch
    }

    /// The property as read over adb; one for another boot is not ours.
    public mutating func propertyRead(_ property: KeyStoreReadyProperty) {
        guard startedAt != nil, property.bootID == bootID else { return }
        propertyEpoch = property.epoch
    }

    public var keyMintDeadline: TimeInterval? { startedAt.map { $0 + KeyStoreTiming.keyMintReady } }

    /// Nil until adb has connected: the clock does not run before.
    public var propertyDeadline: TimeInterval? {
        guard let startedAt, let firstAdbAt else { return nil }
        return max(startedAt, firstAdbAt) + KeyStoreTiming.property
    }

    public func outcome(at now: TimeInterval) -> Outcome {
        guard startedAt != nil else { return .waiting }
        let keyMintReady = readyEpoch != nil
        let propertySet = propertyEpoch != nil && propertyEpoch == readyEpoch
        if keyMintReady && propertySet { return .ready }
        if !keyMintReady, let due = keyMintDeadline, now > due { return .failed(.keyMintNotReady) }
        if !propertySet, let due = propertyDeadline, now > due { return .failed(.propertyNotSet) }
        return .waiting
    }
}

/// The bootstrap on 704. The host makes one connection per boot: it
/// retries to connect until one is accepted and never makes another, whatever
/// happens to that one, so a listener that takes 704 afterwards gets nothing.
public struct KeyStoreBootstrapRule: Equatable, Sendable {
    private var connected = false
    private var acknowledged = false

    public init() {}

    /// Whether the host may try to open a connection to 704: until one is
    /// accepted. A refused attempt leaves the allowance, so the host retries.
    public var mayConnect: Bool { !connected }

    /// A connection to 704 was accepted: the boot's one connection. Later calls change nothing.
    public mutating func connectionAccepted() {
        connected = true
    }

    public mutating func acknowledgementReceived() {
        guard connected else { return }
        acknowledged = true
    }

    public var isAcknowledged: Bool { acknowledged }

    /// The time after which a boot with no BOOTSTRAP_ACK stops with T15.
    public func acknowledgementDeadline(bootStartedAt: TimeInterval) -> TimeInterval {
        bootStartedAt + KeyStoreTiming.bootstrapAcknowledgement
    }

    /// The deadline for the HALs' ACK and READY, which starts at the ACK.
    public func halDeadline(acknowledgedAt: TimeInterval) -> TimeInterval {
        acknowledgedAt + KeyStoreTiming.halDeadline
    }
}

/// What the host does when a key-store boot fails: the whole guest
/// restarts once per run, and a second failure stops it with T15.
public struct KeyStoreRecovery: Equatable, Sendable {
    public enum Trigger: Equatable, Sendable {
        case readinessFailed(KeyStoreReadiness.Failure)
        /// The boot ended, or the bootstrap connection closed, before BOOTSTRAP_ACK.
        case endedBeforeAcknowledgement
        /// A proof that keeps failing for 30 s on a port whose HAL had acknowledged.
        case proofKeptFailing(KeyStoreRole)
        case crashLoop(KeyStoreRole)
        /// No BOOTSTRAP_ACK within ten minutes: always a stop.
        case noAcknowledgement
    }

    public enum Action: Equatable, Sendable {
        case restartGuest
        /// T15, with Try Again.
        case stop
    }

    public private(set) var restarts = 0

    public init() {}

    public mutating func failed(_ trigger: Trigger) -> Action {
        if trigger == .noAcknowledgement { return .stop }
        guard restarts == 0 else { return .stop }
        restarts += 1
        return .restartGuest
    }
}

/// A HAL restarting within a boot (R10): the third restart of one role within
/// five minutes is a crash loop.
public struct KeyStoreRestartWindow: Equatable, Sendable {
    private var restarts: [KeyStoreRole: [TimeInterval]] = [:]

    public init() {}

    /// Notes a restart; true when this one makes the third within the window.
    public mutating func restarted(_ role: KeyStoreRole, at time: TimeInterval) -> Bool {
        var times = (restarts[role] ?? []).filter { time - $0 < KeyStoreTiming.crashLoopWindow }
        times.append(time)
        restarts[role] = times
        return times.count >= KeyStoreTiming.crashLoopRestarts
    }
}

/// One answer per REKEY_RECORD (r6, N4): REPLACE, SKIP or LOST, echoing the
/// record's request id. The ledger serves both ends. The HAL holds a slot from
/// its REKEY_RECORD until the answer, REKEY_DONE, a dropped connection, or 5 s
/// after the record; a late or stale answer is dropped. The host's ledger says
/// which records still need their answer, and tells it when an answer came too
/// late to count.
public struct KeyStoreRekeyAnswers: Equatable, Sendable {
    public enum Disposition: Equatable, Sendable {
        /// The answer counts: the record was open and within its hold.
        case accepted
        /// No such record, or its request id is not open.
        case unknown
        /// The record has its answer already.
        case duplicate
        /// The hold ended first; the HAL has dropped the answer.
        case late
    }

    private enum State: Equatable, Sendable {
        case open(since: TimeInterval)
        case answered
        case released
    }

    private var records: [UInt32: State] = [:]

    public init() {}

    /// A REKEY_RECORD with this request id was sent or received. An id that is
    /// still open or answered in this run cannot be reused.
    @discardableResult
    public mutating func record(id: UInt32, at time: TimeInterval) -> Bool {
        guard records[id] == nil else { return false }
        records[id] = .open(since: time)
        return true
    }

    /// An answer for `id` was sent or received.
    public mutating func answer(id: UInt32, at time: TimeInterval) -> Disposition {
        switch records[id] {
        case nil: return .unknown
        case .answered: return .duplicate
        case .released: return .late
        case .open(let since):
            if time - since >= KeyStoreTiming.rekeyAnswerHold {
                records[id] = .released
                return .late
            }
            records[id] = .answered
            return .accepted
        }
    }

    /// Releases every hold that has run out; the ids released.
    public mutating func expire(at time: TimeInterval) -> [UInt32] {
        var released: [UInt32] = []
        for (id, state) in records {
            if case .open(let since) = state, time - since >= KeyStoreTiming.rekeyAnswerHold {
                records[id] = .released
                released.append(id)
            }
        }
        return released.sorted()
    }

    /// REKEY_DONE, or a dropped connection: every hold still open is released.
    public mutating func close() -> [UInt32] {
        let open = openRecords
        for id in open { records[id] = .released }
        return open
    }

    /// The records that still wait for an answer.
    public var openRecords: [UInt32] {
        records.compactMap { id, state in
            if case .open = state { return id }
            return nil
        }.sorted()
    }
}
