// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation

/// Why the recovery code cannot be shown, as states the screens will word. A
/// problem that a re-seal on a code entry repairs says so (`repairedByCode`).
enum KeyStoreCodeProblem: Equatable, Sendable {
    /// The `code` key is not on this device (T23): lost with a restore, never made
    /// here (T26), or the index names the keys of another app (T8).
    case keyAbsent
    /// The code file is not in the folder.
    case fileMissing
    /// The code file is not the one the index names for this store, generation
    /// and key, or it is cut off.
    case fileDamaged
    /// The key does not open the file, or what it opens is not the file's own.
    case doesNotOpen
    /// What the file held does not open the recovery file, or is not the code
    /// of the generation's escrow key: it is not shown.
    case opensNothing
}

/// What a view of the recovery code gave. Every state but `code` shows nothing.
enum KeyStoreCodeView: Equatable, Sendable {
    /// The 15 bytes of the code, opened through a fresh check of the owner and
    /// proved to open the recovery file.
    case code(Data)
    /// The check of the owner cannot be asked (T21b): Face ID denied to the app,
    /// no face or finger enrolled, lockout, no passcode. Not a failed try.
    case unavailable
    /// The owner declined the check.
    case cancelled
    /// The code is not kept in a state that can be shown (T21 and T23): entering
    /// it stores it again.
    case cannotShow(KeyStoreCodeProblem)
}

/// Whether this device keeps the recovery code, from what a start can see
/// without using the `code` key (T23).
enum KeyStoreCodeState: Equatable, Sendable {
    case stored
    case notStored(KeyStoreCodeProblem)
}

extension GuestKeyStore {
    /// The locked store's generation entry, and whether this app's keys are the
    /// ones it names; nil when the disk is not locked.
    private func lockedEntry() throws -> (store: String, entry: KeyStoreIndex.Generation, keysHere: Bool)? {
        if try readJournal() != nil { throw KeyStoreError.journalPending }
        guard let locked = try readRecord().keyStore else { return nil }
        guard let reading = try readIndexReading(), let index = reading.index else { throw KeyStoreError.indexLost }
        guard index.store == locked.store, let entry = index.entry(locked.generation) else {
            throw KeyStoreError.damaged(KeyStoreName.indexFile)
        }
        if case .own = reading { return (index.store, entry, true) }
        return (index.store, entry, false)
    }

    /// What can be known of the code file without asking the owner: the `code` key
    /// is here, and the file is the one the index names for it. Nothing uses the
    /// key; its public key is looked up, which asks nobody.
    private func checkedCodeFile(
        store: String, entry: KeyStoreIndex.Generation, keysHere: Bool
    ) throws -> (problem: KeyStoreCodeProblem?, ciphertext: Data, header: Data, tag: String) {
        func problem(_ problem: KeyStoreCodeProblem) -> (KeyStoreCodeProblem?, Data, Data, String) {
            (problem, Data(), Data(), "")
        }
        guard keysHere, let role = entry.code, try present(role) else { return problem(.keyAbsent) }
        guard let name = entry.codeFile else { return problem(.fileMissing) }
        let file: Data
        do {
            guard let read = try read(name) else { return problem(.fileMissing) }
            file = read
        } catch KeyStoreError.damaged {
            return problem(.fileDamaged)
        }
        guard let header = KeyFileHeader.parse(file), header.kind == .code,
            header.store == KeyStoreName.storeBytes(store), Int(header.generation) == entry.generation,
            header.keyID == KeyStoreHex.decode(Self.keyID(ofTag: role.tag)),
            header.publicKeyDigest.map(KeyStoreHex.encode) == role.publicKeySHA256
        else { return problem(.fileDamaged) }
        // A file that stops where its header does holds nothing the key could open.
        guard file.count > header.length else { return problem(.fileDamaged) }
        return (nil, Data(file.dropFirst(header.length)), Data(file.prefix(header.length)), role.tag)
    }

    /// T23 and T21 from what needs no check: whether the code is kept here. A
    /// start asks this, and never uses the `code` key.
    func codeKeyState() throws -> KeyStoreCodeState? {
        guard let locked = try lockedEntry() else { return nil }
        if let problem = try checkedCodeFile(store: locked.store, entry: locked.entry, keysHere: locked.keysHere).problem {
            return .notStored(problem)
        }
        return .stored
    }

    /// A view of the recovery code (T21, T21b): everything that needs no check
    /// comes first, so a code that cannot be shown does not ask for the owner;
    /// then one fresh check of the owner, which the chip enforces, opens the
    /// code file; and the code is shown only once it has opened the recovery file,
    /// whose escrow key is the generation's.
    func viewCode() throws -> KeyStoreCodeView {
        guard let locked = try lockedEntry() else { throw KeyStoreError.notLocked }
        let checked = try checkedCodeFile(store: locked.store, entry: locked.entry, keysHere: locked.keysHere)
        if let problem = checked.problem { return .cannotShow(problem) }
        let plaintext: Data
        do {
            plaintext = try chip.decryptAfterOwnerCheck(checked.ciphertext, tag: checked.tag)
        } catch ChipKeyError.unavailable {
            return .unavailable
        } catch ChipKeyError.cancelled {
            return .cancelled
        } catch ChipKeyError.absent {
            return .cannotShow(.keyAbsent)
        } catch ChipKeyError.failed {
            return .cannotShow(.doesNotOpen)
        }
        guard plaintext.count == 32 + KeyStoreRecoveryFile.codeLength,
            plaintext.prefix(32) == Data(SHA256.hash(data: checked.header))
        else { return .cannotShow(.doesNotOpen) }
        let code = Data(plaintext.suffix(KeyStoreRecoveryFile.codeLength))
        // The file opens with the code, and the key that code makes is the generation's: the
        // header's store and generation are what the escrow key is made from.
        let recoveryFile: Data?
        do {
            recoveryFile = try read(locked.entry.recoveryFile)
        } catch KeyStoreError.damaged {
            // Longer than a recovery file is: as unusable as one that is cut short or does not open.
            return .cannotShow(.opensNothing)
        }
        guard let file = recoveryFile, KeyStoreRecoveryFile.open(file: file, code: code) != nil,
            let header = KeyFileHeader.parse(file),
            KeyStoreRecoveryFile.escrowPublicKey(code: code, store: header.store, generation: header.generation)
                .map(KeyStoreHex.encode) == locked.entry.escrowPublicKey
        else { return .cannotShow(.opensNothing) }
        return .code(code)
    }

    /// Enters the recovery code as it is typed or pasted: a re-seal on the code
    /// it spells. A typo is `codeMistyped`, and nothing is read for it.
    func reseal(entering text: String, options: KeyStoreResealOptions = KeyStoreResealOptions()) throws -> KeyStoreResealOutcome {
        let code: Data
        do {
            code = try RecoveryCode.code(from: text)
        } catch {
            throw KeyStoreError.codeMistyped
        }
        return try reseal(code: code, options: options)
    }
}
