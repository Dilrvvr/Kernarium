// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The Bluetooth address and salt a run's controller has: the installation's own, which the runtime keeps beside the
/// identity file (`InstanceFiles.bluetoothFile`, `darwin/device/block/README.md`), or values made for this run alone.
///
/// The file's values are used only when every rule of the runtime's own reader holds (`RuntimeIdentityFiles`, which
/// follows `readIdentityFile` and `readBluetoothFile`): both files are regular files of at most 4096 bytes in the
/// runtime's flat-object grammar, the identity file has exactly `schema` (the number 1), `serialno` and `ethernet_mac`,
/// the Bluetooth file has exactly `schema` (the number 1), `serialno`, `bluetooth_address` and `bluetooth_salt`, no
/// member twice, its `serialno` is the identity file's, the address is six octets that are locally administered and
/// unicast and not `02:00:00:00:00:00`, and the salt is 64 hexadecimal digits, not all zero. A start that could not take
/// the installation's lock (`identity.lock` beside the identity file is no regular file) took values it did not save:
/// the files are then not the start's. Nor are they when the application cannot tell which pair the start used
/// (`IdentityObservation`: a new data disk whose start left the old pair, a pair replaced after the runtime read it, a
/// name it could not look at): a usable pair that this start may not have used gives no controller for that start.
/// Otherwise (no file, a damaged or foreign one, a start whose identity was not saved, a run that stated identity
/// values the application cannot read) the run's values are made from the system's random bytes. They live in memory
/// for the run only: they are never written, logged or sent, and the run's `GuestIdentifiers` carries them so the start
/// log's masks take them out.
public struct ControllerIdentity: Equatable, Sendable {
    /// The controller's own address, public type.
    public let address: HciAddress
    /// 32 bytes the peers' addresses derive from.
    public let salt: [UInt8]
    /// Whether the values are the installation's (from the file) and not this run's.
    public let fromFile: Bool

    public init(address: HciAddress, salt: [UInt8], fromFile: Bool) {
        self.address = HciAddress(type: 0, bytes: address.bytes)
        self.salt = salt
        self.fromFile = fromFile
    }

    /// The six octets in the order of the text form (the most significant first), for masking.
    public var addressOctets: [UInt8] { address.bytes.reversed() }

    /// The salt as the Bluetooth file spells it: 64 lowercase hexadecimal digits.
    public var saltText: String { salt.map { String(format: "%02x", $0) }.joined() }

    /// Values for this run alone.
    public static func runOnly(random: (Int) -> [UInt8] = HciController.systemRandom) -> ControllerIdentity {
        var salt = random(32)
        while salt.count < 32 { salt.append(0x5a) }
        // A salt of zeros is no salt (the runtime refuses it too).
        if salt.allSatisfy({ $0 == 0 }) { salt[0] = 1 }
        return ControllerIdentity(address: HciAddress.randomLocal(using: random), salt: Array(salt.prefix(32)), fromFile: false)
    }

    /// What a run's controller has, and whether the run may have a controller at all.
    public enum Choice: Equatable, Sendable {
        /// The installation's values, and this start used them.
        case installation(ControllerIdentity)
        /// The files hold no usable pair: the run's own values.
        case runOnly
        /// The files hold a usable pair and the application cannot tell that this start used it (see
        /// `IdentityObservation`): the pair may be another installation's, so there is no controller for this start.
        case unconfirmed
    }

    /// The installation's values when this start used them (`IdentityObservation`), the run's own when no usable pair
    /// is saved, and nothing when a usable pair is saved that this start may not have used. `before` is what the
    /// application saw before the start, nil when it saw none. The pair and the evidence come from one look.
    public static func choose(identityFile: URL, before: IdentityObservation?) -> Choice {
        let now = IdentityObservation.read(identityFile: identityFile)
        guard let saved = now.usablePair else { return .runOnly }
        guard let before, IdentityObservation.startUsedThePair(before: before, now: now) else { return .unconfirmed }
        return .installation(saved)
    }

    /// The installation's values, or nil unless every rule above holds.
    public static func reading(identityFile: URL) -> ControllerIdentity? {
        RuntimeIdentityFiles.lockUsable(besideIdentity: identityFile) ? filesHold(identityFile: identityFile) : nil
    }

    /// The values the two files hold when they satisfy the runtime's reader, whatever the lock is.
    static func filesHold(identityFile: URL) -> ControllerIdentity? {
        let limit = GuestIdentifiers.identityFileLimit
        let sibling = identityFile.deletingLastPathComponent().appendingPathComponent(InstanceFiles.bluetoothFile)
        guard
            let identity = BoundedFile.readRegular(identityFile, limit: limit), identity.count <= limit,
            let serial = RuntimeIdentityFiles.identitySerial(identity),
            let bluetooth = BoundedFile.readRegular(sibling, limit: limit), bluetooth.count <= limit,
            let values = RuntimeIdentityFiles.bluetoothValues(bluetooth, serial: serial)
        else { return nil }
        return ControllerIdentity(address: HciAddress(type: 0, bytes: values.address.reversed()), salt: values.salt, fromFile: true)
    }
}
