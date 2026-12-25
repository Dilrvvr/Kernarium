// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation

/// What this device reads of its own faces or fingers: the state hash of
/// `LAContext.domainState.biometry`, which changes when one is added or removed.
/// Nothing here is ever sent, logged or stored.
public enum BiometricDomain: Equatable, Sendable {
    case hash([UInt8])
    /// No nonempty hash could be read.
    case unavailable
}

/// The app's one random secret of this device, which a setup's tag is made with.
public enum PairingSecretRead: Equatable, Sendable {
    case absent
    case present([UInt8])
    /// Something is stored and cannot be read now: nothing is replaced.
    case unreadable
}

/// Where the app secret lives: the Keychain, this device only, not synchronised
/// and not in a backup that another device can restore. It is made at the first
/// setup and kept when an Android is erased.
public protocol PairingSecretStore: Sendable {
    func read() -> PairingSecretRead
    /// The stored secret, made first where there is none; another maker that won
    /// the race is read, never replaced.
    func createIfAbsent() -> PairingSecretRead
}

/// What the tag of a setup is made of, besides the app secret and the domain state.
public struct PairingBinding: Equatable, Sendable {
    /// The virtual machine: `PairingMachine.key`.
    public var machine: String
    /// The machine's generation (`PairingGenerations`).
    public var generation: [UInt8]
    public var user: UInt32
    public var template: UInt32
    public var enrolmentNonce: [UInt8]

    public init(machine: String, generation: [UInt8], user: UInt32, template: UInt32, enrolmentNonce: [UInt8]) {
        self.machine = machine
        self.generation = generation
        self.user = user
        self.template = template
        self.enrolmentNonce = enrolmentNonce
    }
}

public enum PairingMachine {
    /// The key a virtual machine's records are filed under: the ordinary one has a fixed name that is
    /// no identifier, an isolated instance one of its own, and every other one its own identifier.
    public static func key(_ machine: VirtualMachineID?, instance: String? = nil) -> String {
        if let machine { return machine.rawValue }
        return instance.map { "instance." + $0 } ?? "ordinary"
    }
}

/// The tag a setup returns to Android and a scan must reproduce: HMAC-SHA256, with the
/// app secret as the key, over the version, the machine, its generation, the user, the
/// template, the setup's nonce and the device's current domain state, each as a length
/// and its bytes. A copy of Android's data on another machine, another device or after
/// an erase has another machine, generation or secret; other faces have another state:
/// each reproduces another tag, which the guest's stored one then is not.
public enum PairingTag {
    public static let size = BiometricProtocol.secretSize
    static let label = Array("andarium.faceid.tag".utf8)

    public static func make(secret: [UInt8], binding: PairingBinding, domain: [UInt8]) -> [UInt8] {
        var message: [UInt8] = []
        func field(_ bytes: [UInt8]) {
            let count = UInt32(bytes.count)
            message += [24, 16, 8, 0].map { UInt8(truncatingIfNeeded: count >> UInt32($0)) }
            message += bytes
        }
        func word(_ value: UInt32) -> [UInt8] { [24, 16, 8, 0].map { UInt8(truncatingIfNeeded: value >> UInt32($0)) } }
        field(label + [1])
        field(Array(binding.machine.utf8))
        field(binding.generation)
        field(word(binding.user))
        field(word(binding.template))
        field(binding.enrolmentNonce)
        field(domain)
        return Array(HMAC<SHA256>.authenticationCode(for: message, using: SymmetricKey(data: secret)))
    }

    /// Whether the two tags are the same, without stopping at the first difference.
    public static func equal(_ first: [UInt8], _ second: [UInt8]) -> Bool {
        guard first.count == second.count else { return false }
        var difference: UInt8 = 0
        for (left, right) in zip(first, second) { difference |= left ^ right }
        return difference == 0
    }
}

/// The random 32 bytes that say which life of a virtual machine a tag belongs to. One is
/// made before the machine's first setup and kept across setups and restores of a
/// snapshot; it is retired when the machine's Android is erased or the machine is
/// deleted. It is a file of its own beside the machines' folders, so that neither a
/// snapshot nor a copy of a machine carries it, and it is left out of backups.
public struct PairingGenerations: Sendable {
    public enum Read: Equatable, Sendable {
        case absent
        case present([UInt8])
        /// There is a file and it cannot be used now: nothing replaces it.
        case unreadable
    }

    public let root: URL
    private let disk: any VirtualMachineDisk
    private let random: @Sendable () -> [UInt8]
    private static let makers = NSLock()
    static let magic = Array("AFG1".utf8)
    static let suffix = ".generation"

    public init(
        root: URL, disk: any VirtualMachineDisk = SystemVirtualMachineDisk(),
        random: @escaping @Sendable () -> [UInt8] = {
            (0..<BiometricProtocol.secretSize).map { _ in UInt8.random(in: 0...255) }
        }
    ) {
        self.root = root
        self.disk = disk
        self.random = random
    }

    /// `Application Support/FaceID/`; nil where it cannot be found.
    public static func standard() -> PairingGenerations? {
        guard
            let support = try? FileManager.default.url(
                for: .applicationSupportDirectory, in: .userDomainMask, appropriateFor: nil, create: true)
        else { return nil }
        return PairingGenerations(root: support.appendingPathComponent("FaceID", isDirectory: true))
    }

    private func file(_ machine: String) -> URL { root.appendingPathComponent(machine + Self.suffix) }

    public func read(_ machine: String) -> Read {
        let url = file(machine)
        do {
            guard let facts = try disk.facts(of: url) else { return .absent }
            guard facts.kind == .file, facts.size == UInt64(Self.magic.count + BiometricProtocol.secretSize) else {
                return .unreadable
            }
            let bytes = Array(try disk.read(url))
            guard bytes.starts(with: Self.magic) else { return .unreadable }
            return .present(Array(bytes.dropFirst(Self.magic.count)))
        } catch  where InstanceFiles.isNoSuchFile(error) {
            return .absent
        } catch {
            return .unreadable
        }
    }

    /// The machine's generation, made first where it has none (staged and moved into place whole). Nil
    /// where it cannot be read or made: a setup then does not go on.
    public func ensure(_ machine: String) -> [UInt8]? {
        // Foundation's move checks for the destination and then renames, so makers in this process are
        // serialised here; a file is only ever put in place whole.
        Self.makers.lock()
        defer { Self.makers.unlock() }
        switch read(machine) {
        case .present(let generation): return generation
        case .unreadable: return nil
        case .absent: break
        }
        let made = random()
        guard made.count == BiometricProtocol.secretSize else { return nil }
        let staged = root.appendingPathComponent(".\(UUID().uuidString).staged")
        do {
            try disk.makeDirectory(root, intermediates: true)
            try disk.excludeFromBackup(root)
            try disk.write(Data(Self.magic + made), to: staged)
        } catch {
            return nil
        }
        do { try disk.move(staged, to: file(machine)) } catch { try? disk.remove(staged) }
        // What is on disk is the generation, whoever put it there.
        if case .present(let stored) = read(machine) { return stored }
        return nil
    }

    /// The machine's generation is over: no tag made under it is reproduced again. True where
    /// there is none afterwards.
    @discardableResult
    public func retire(_ machine: String) -> Bool {
        do {
            try disk.remove(file(machine))
            return true
        } catch  where InstanceFiles.isNoSuchFile(error) {
            return true
        } catch {
            return false
        }
    }
}
