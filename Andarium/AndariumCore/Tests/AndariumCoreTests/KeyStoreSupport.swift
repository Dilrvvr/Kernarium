// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Darwin
import Foundation
import Testing
@testable import AndariumCore

/// A software stand-in for the chip's keys, for tests only: P-256 keys in a
/// dictionary, and an ECIES of its own (the real one is the keychain's, with
/// Apple's algorithm; nothing here is its wire format). A test can read and
/// restore its whole state, which is what a crash leaves in the keychain, and
/// make any one call fail.
final class SoftChipKeys: ChipKeys, @unchecked Sendable {
    private let lock = NSLock()
    private var keys: [String: P256.KeyAgreement.PrivateKey] = [:]
    private var roles: [String: ChipRole] = [:]
    private var failures: [String: any Error] = [:]
    private var corrupt = false
    /// Calls by name, for a test that asserts one was not made.
    private(set) var calls: [String] = []
    /// The same calls with the tag they were for, as "call tag".
    private(set) var tagCalls: [String] = []

    init(state: [String: Data] = [:]) {
        for (tag, raw) in state { keys[tag] = try? P256.KeyAgreement.PrivateKey(rawRepresentation: raw) }
    }

    var state: [String: Data] {
        lock.lock()
        defer { lock.unlock() }
        return keys.mapValues { $0.rawRepresentation }
    }

    var tags: [String] { state.keys.sorted() }

    /// Makes the next call named `call` (`makeKey`, `publicKey`, `deleteKey`,
    /// `tags`, `encrypt`, `decrypt`) throw `error`, once.
    func fail(_ call: String, with error: any Error) {
        lock.lock()
        defer { lock.unlock() }
        failures[call] = error
    }

    /// Every decrypt answers with its last byte changed, as a key that opens
    /// the file to something other than what was sealed would.
    func corruptDecrypts(_ on: Bool = true) {
        lock.lock()
        defer { lock.unlock() }
        corrupt = on
    }

    private func enter(_ call: String, tag: String? = nil) throws {
        lock.lock()
        defer { lock.unlock() }
        calls.append(call)
        if let tag { tagCalls.append("\(call) \(tag)") }
        if let error = failures.removeValue(forKey: call) { throw error }
    }

    func makeKey(tag: String, role: ChipRole) throws -> Data {
        try enter("makeKey", tag: tag)
        lock.lock()
        defer { lock.unlock() }
        guard keys[tag] == nil else { throw ChipKeyError.exists }
        let key = P256.KeyAgreement.PrivateKey()
        keys[tag] = key
        roles[tag] = role
        return key.publicKey.x963Representation
    }

    func publicKey(tag: String) throws -> Data? {
        try enter("publicKey", tag: tag)
        lock.lock()
        defer { lock.unlock() }
        return keys[tag]?.publicKey.x963Representation
    }

    func deleteKey(tag: String) throws {
        try enter("deleteKey", tag: tag)
        lock.lock()
        defer { lock.unlock() }
        keys[tag] = nil
        roles[tag] = nil
    }

    func tags(withPrefix prefix: String) throws -> [String] {
        try enter("tags")
        lock.lock()
        defer { lock.unlock() }
        return keys.keys.filter { $0.hasPrefix(prefix) }.sorted()
    }

    func encrypt(_ plaintext: Data, to publicKey: Data) throws -> Data {
        try enter("encrypt")
        let recipient = try P256.KeyAgreement.PublicKey(x963Representation: publicKey)
        let ephemeral = P256.KeyAgreement.PrivateKey()
        let secret = try ephemeral.sharedSecretFromKeyAgreement(with: recipient)
        let key = secret.hkdfDerivedSymmetricKey(
            using: SHA256.self, salt: Data(), sharedInfo: ephemeral.publicKey.x963Representation, outputByteCount: 32)
        let box = try AES.GCM.seal(plaintext, using: key)
        return ephemeral.publicKey.x963Representation + box.combined!
    }

    /// The role of the key under `tag`: what it was made for, or what its tag says
    /// after a restore of the keychain's state.
    private func roleOf(_ tag: String) -> ChipRole? {
        if let made = roles[tag] { return made }
        let parts = tag.split(separator: ".")
        return parts.count >= 2 ? ChipRole(rawValue: String(parts[parts.count - 2])) : nil
    }

    func decrypt(_ ciphertext: Data, tag: String) throws -> Data {
        try enter("decrypt", tag: tag)
        lock.lock()
        let key = keys[tag]
        let role = roleOf(tag)
        lock.unlock()
        guard let key else { throw ChipKeyError.absent }
        // The `code` key's rule asks the owner at each use: no call without the check opens it.
        guard role != .code else { throw ChipKeyError.failed(-25293) }
        return try open(ciphertext, with: key)
    }

    /// What the owner's check answers while a test scripts it: nil, the owner passes.
    private var ownerAnswer: ChipKeyError?
    /// The owner's checks that were asked, one for each call of `decryptAfterOwnerCheck` on a present key.
    private(set) var ownerChecksAsked = 0

    /// Forgets the calls and the checks counted so far.
    func resetCounts() {
        lock.lock()
        defer { lock.unlock() }
        calls = []
        tagCalls = []
        ownerChecksAsked = 0
    }

    func answerOwnerChecks(with error: ChipKeyError?) {
        lock.lock()
        defer { lock.unlock() }
        ownerAnswer = error
    }

    func decryptAfterOwnerCheck(_ ciphertext: Data, tag: String) throws -> Data {
        try enter("decryptAfterOwnerCheck", tag: tag)
        lock.lock()
        let key = keys[tag]
        let role = roleOf(tag)
        // A key that is not there asks nobody; every other call asks.
        if key != nil { ownerChecksAsked += 1 }
        let answer = ownerAnswer
        lock.unlock()
        guard let key else { throw ChipKeyError.absent }
        guard role == .code else { throw ChipKeyError.failed(-50) }
        if let answer { throw answer }
        return try open(ciphertext, with: key)
    }

    private func open(_ ciphertext: Data, with key: P256.KeyAgreement.PrivateKey) throws -> Data {
        guard ciphertext.count > 65 else { throw ChipKeyError.failed(-1) }
        let ephemeral = try P256.KeyAgreement.PublicKey(x963Representation: ciphertext.prefix(65))
        let secret = try key.sharedSecretFromKeyAgreement(with: ephemeral)
        let symmetric = secret.hkdfDerivedSymmetricKey(
            using: SHA256.self, salt: Data(), sharedInfo: ciphertext.prefix(65), outputByteCount: 32)
        do {
            var plain = try AES.GCM.open(AES.GCM.SealedBox(combined: ciphertext.dropFirst(65)), using: symmetric)
            lock.lock()
            let flip = corrupt
            lock.unlock()
            if flip, !plain.isEmpty { plain[plain.count - 1] ^= 1 }
            return plain
        } catch {
            throw ChipKeyError.failed(-2)
        }
    }
}

/// Randomness that counts up from a seed, so a test can know each name a run
/// draws and two runs of one test draw the same.
final class CountingEntropy: @unchecked Sendable {
    private let lock = NSLock()
    private var counter: UInt64 = 0
    private let seed: UInt8

    init(seed: UInt8 = 1) { self.seed = seed }

    var entropy: KeyStoreEntropy {
        KeyStoreEntropy { [self] count in
            lock.lock()
            defer { lock.unlock() }
            var result = Data()
            while result.count < count {
                counter += 1
                result.append(contentsOf: SHA256.hash(data: Data([seed]) + withUnsafeBytes(of: counter) { Data($0) }))
            }
            return result.prefix(count)
        }
    }
}

/// Randomness that answers the draws of one length from `answers` first, one
/// after the other (the last again and again when `repeating`), and counts on
/// from a seed for everything else: a test that makes a draw collide.
final class ScriptedEntropy: @unchecked Sendable {
    private let lock = NSLock()
    private var answers: [Data]
    private let length: Int
    private let repeating: Bool
    private let counting: KeyStoreEntropy

    init(length: Int, answers: [Data], repeating: Bool = false, seed: UInt8 = 5) {
        self.length = length
        self.answers = answers
        self.repeating = repeating
        counting = CountingEntropy(seed: seed).entropy
    }

    var entropy: KeyStoreEntropy {
        KeyStoreEntropy { [self] count in
            lock.lock()
            defer { lock.unlock() }
            if count == length, let first = answers.first {
                if !repeating || answers.count > 1 { answers.removeFirst() }
                return first
            }
            return counting.bytes(count)
        }
    }
}

/// The file and chip calls of one run, numbered from 1 in the order they are
/// made: each call that changes a file or a key keeps a copy of the guest's
/// folder and of the chip's keys from before it (an APFS clone, so cheap),
/// which is the state a crash just before that call leaves; and one call, or
/// the first that matches, can be made to fail with a real error instead.
/// It lives in the test target: no production type has a hook.
final class KeyStoreKills: @unchecked Sendable {
    struct Call: Equatable {
        var name: String
        var path: String
    }

    struct Capture {
        var folder: URL
        var chip: [String: Data]
    }

    private let lock = NSLock()
    private let live = SnapshotFileOperations.live
    let directory: URL
    let chip: SoftChipKeys
    private var captureRoot: URL
    private let captureBase: URL
    private var phase = 0
    private var failure: (matches: @Sendable (Int, Call) -> Bool, error: any Error)?
    private var recorded: [Call] = []
    private var captured: [Capture] = []

    init(directory: URL, chip: SoftChipKeys, captureTo: URL) {
        self.directory = directory
        self.chip = chip
        captureBase = captureTo
        captureRoot = captureTo.appendingPathComponent("p0", isDirectory: true)
        try? FileManager.default.createDirectory(at: captureRoot, withIntermediateDirectories: true)
    }

    /// Forgets the calls and captures so far: the next call is number 1 again.
    func reset() {
        lock.lock()
        defer { lock.unlock() }
        phase += 1
        captureRoot = captureBase.appendingPathComponent("p\(phase)", isDirectory: true)
        try? FileManager.default.createDirectory(at: captureRoot, withIntermediateDirectories: true)
        recorded = []
        captured = []
        failure = nil
    }

    /// Fails call number `call` (from 1), once.
    func fail(call: Int, with error: any Error = POSIXError(.EIO)) {
        lock.lock()
        defer { lock.unlock() }
        failure = ({ number, _ in number == call }, error)
    }

    func fail(when matches: @escaping @Sendable (Call) -> Bool, with error: any Error = POSIXError(.EIO)) {
        lock.lock()
        defer { lock.unlock() }
        failure = ({ _, call in matches(call) }, error)
    }

    var calls: [Call] {
        lock.lock()
        defer { lock.unlock() }
        return recorded
    }

    /// Capture `n` is the state before call `n + 1`; the last is after the final call.
    var captures: [Capture] {
        lock.lock()
        defer { lock.unlock() }
        return captured
    }

    /// The state after the last call, which ends the run: with it there is one
    /// capture per instrumented call and one for the end, and a run that has
    /// fewer or more is a failed test, not a shorter list of crash points.
    @discardableResult
    func captureNow(sourceLocation: SourceLocation = #_sourceLocation) -> Capture? {
        lock.lock()
        defer { lock.unlock() }
        let capture = captureLocked(sourceLocation: sourceLocation)
        #expect(
            captured.count == recorded.count + 1,
            "\(captured.count) captures for \(recorded.count) calls: one before each call and one after the last",
            sourceLocation: sourceLocation)
        return capture
    }

    /// A clone that fails fails the test at once: a crash point that was not
    /// kept is a crash point that was not tested.
    private func captureLocked(sourceLocation: SourceLocation = #_sourceLocation) -> Capture? {
        let copy = captureRoot.appendingPathComponent(String(format: "%03d", captured.count))
        guard clonefile(directory.path, copy.path, 0) == 0 else {
            Issue.record(
                "kill-point capture \(captured.count) was not kept: \(String(cString: strerror(errno)))",
                sourceLocation: sourceLocation)
            return nil
        }
        let capture = Capture(folder: copy, chip: chip.state)
        captured.append(capture)
        return capture
    }

    private func enter(_ name: String, _ path: String) throws {
        lock.lock()
        defer { lock.unlock() }
        let call = Call(name: name, path: path)
        recorded.append(call)
        _ = captureLocked()
        if let failure, failure.matches(recorded.count, call) {
            self.failure = nil
            throw failure.error
        }
    }

    var operations: SnapshotFileOperations {
        let live = self.live
        var operations = SnapshotFileOperations(
            createDirectory: { [self] in try enter("createDirectory", $0.path); try live.createDirectory($0) },
            clone: { [self] in try enter("clone", $1.path); try live.clone($0, $1) },
            rename: { [self] in try enter("rename", $1.path); try live.rename($0, $1) },
            write: { [self] in try enter("write", $1.path); try live.write($0, $1) },
            flush: { [self] in try enter("flush", $0.path); try live.flush($0) },
            remove: { [self] in try enter("remove", $0.path); try live.remove($0) },
            list: { [self] in try enter("list", $0.path); return try live.list($0) },
            volumeClones: { live.volumeClones($0) }
        )
        operations.renameExclusive = { [self] in try enter("renameExclusive", $1.path); try live.renameExclusive($0, $1) }
        return operations
    }

    /// The chip with the calls that make or delete a key numbered like the file calls.
    var chipKeys: any ChipKeys { KillableChip(kills: self) }

    fileprivate func enterChip(_ name: String, _ tag: String) throws { try enter(name, tag) }

    private struct KillableChip: ChipKeys {
        let kills: KeyStoreKills

        func makeKey(tag: String, role: ChipRole) throws -> Data {
            try kills.enterChip("makeKey", tag)
            return try kills.chip.makeKey(tag: tag, role: role)
        }

        func publicKey(tag: String) throws -> Data? { try kills.chip.publicKey(tag: tag) }

        func deleteKey(tag: String) throws {
            try kills.enterChip("deleteKey", tag)
            try kills.chip.deleteKey(tag: tag)
        }

        func tags(withPrefix prefix: String) throws -> [String] { try kills.chip.tags(withPrefix: prefix) }
        func encrypt(_ plaintext: Data, to publicKey: Data) throws -> Data { try kills.chip.encrypt(plaintext, to: publicKey) }
        func decrypt(_ ciphertext: Data, tag: String) throws -> Data { try kills.chip.decrypt(ciphertext, tag: tag) }
        func decryptAfterOwnerCheck(_ ciphertext: Data, tag: String) throws -> Data {
            try kills.chip.decryptAfterOwnerCheck(ciphertext, tag: tag)
        }
    }
}

/// A stopped guest with a record, and the key store over it, with every call
/// numbered (`KeyStoreKills`).
struct KeyStoreWorld {
    static let bundleID = "test.andarium"

    let fixture: SnapshotFixture
    let chip: SoftChipKeys
    let kills: KeyStoreKills
    let entropy: CountingEntropy

    static func make(seed: UInt8 = 1, chip: SoftChipKeys = SoftChipKeys()) async throws -> KeyStoreWorld {
        let fixture = try await SnapshotFixture.make()
        let captures = fixture.root.appendingPathComponent("captures", isDirectory: true)
        return KeyStoreWorld(
            fixture: fixture, chip: chip,
            kills: KeyStoreKills(directory: fixture.directory, chip: chip, captureTo: captures),
            entropy: CountingEntropy(seed: seed))
    }

    var locations: GuestLocations { fixture.storage.locations }
    var directory: URL { fixture.directory }

    /// The key store with every call counted and able to fail.
    var store: GuestKeyStore {
        GuestKeyStore(
            locations: locations, release: fixture.storage.release, bundleID: Self.bundleID, chip: kills.chipKeys,
            io: kills.operations, entropy: entropy.entropy)
    }

    /// The key store with no counting, over `chip`.
    func plainStore(chip: (any ChipKeys)? = nil, directory: URL? = nil, seed: UInt8 = 9) -> GuestKeyStore {
        GuestKeyStore(
            locations: GuestLocations(directory: directory ?? self.directory), release: fixture.storage.release,
            bundleID: Self.bundleID, chip: chip ?? self.chip, entropy: CountingEntropy(seed: seed).entropy)
    }

    /// The folder and the keys as they were just before call number `index`
    /// (counted from 0 into `kills.captures`), restored into a new folder and
    /// a new chip, with a key store over them that makes no counted call.
    func crashed(at capture: KeyStoreKills.Capture, name: String) throws -> (store: GuestKeyStore, directory: URL, chip: SoftChipKeys) {
        let restored = fixture.root.appendingPathComponent("restored-\(name)", isDirectory: true)
        try? FileManager.default.removeItem(at: restored)
        guard clonefile(capture.folder.path, restored.path, 0) == 0 else { throw POSIXError(.EIO) }
        let restoredChip = SoftChipKeys(state: capture.chip)
        return (plainStore(chip: restoredChip, directory: restored), restored, restoredChip)
    }

    func cleanUp() { fixture.cleanUp() }
}

/// What the guest's folder and the chip hold, for "the old state, byte for byte".
struct KeyStoreSnapshotState: Equatable {
    var files: [String: String]
    var chip: [String]

    init(directory: URL, chip: SoftChipKeys) {
        files = GuestDirectory.describeIgnoringIdentities(directory)
        self.chip = chip.tags
    }
}
