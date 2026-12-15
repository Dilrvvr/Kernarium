// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation
import Testing
@testable import AndariumCore

/// Vectors for the key store's files and derivations. They come from code
/// independent of the Swift (hashlib and hmac, a small P-256 and an AES-GCM
/// of another library), so a mistake common to the code and its tests shows.
private enum Vector {
    static let store = "01234567-89ab-4cde-8f01-23456789abcd"
    static let storeBytes = hex("0123456789ab4cde8f0123456789abcd")
    static let storeTag = hex("01c5ae875d885885")
    static let generation: UInt32 = 3
    static let code = Data((0..<15).map { UInt8(0x10 + $0) })
    static let master = Data((0..<32).map { UInt8(0x20 + $0) })
    static let nonce = Data((0..<12).map { UInt8(0xa0 + $0) })
    static let keyID = Data((0..<16).map { UInt8(0x50 + $0) })
    static let publicKey = Data([4]) + Data((1...64).map { UInt8($0) })

    static let recoveryKey = hex("7d935ba82ac5acbda462f754ed404f42463036e58f6afc00cf80846f92f8a76d")
    static let escrowScalar = hex("5237e818e2004b6ff353633035361c8958a009ce8c841c3a65eef9ed4310f982")
    static let escrowPublic = hex(
        "0457ff239811f4e5a00cbb19483d49aee73f9c1744af3590916c3d7bb6d568dc69c9e22d78746edf814203c78fd22cdc6619f4613c45db56075a0df58e25b64325")
    static let keymintRoot = hex("a7d6d14a31f8e56467bb948655bd0285daaf39512c398d9b4639e9d0e0e08742")
    static let biometricAssert = hex("7d0ca0894e6f4fa1d0096b6f13c88af339960415a69c27ef790b6c4cacf09eec")
    static let weaver = hex("a47ca5aed7b020b3e0a738bf3871f0a2d82a7abb292695ecd230810717a7116b")
    static let sealHeader = hex(
        "4b4e4b532d5345414c010123456789ab4cde8f0123456789abcd03000000505152535455565758595a5b5c5d5e5f0ed3a6ab957ff6f59a9630a473d31a7d04fcb46548b89016196980c7e96584f6"
    )
    static let recoveryHeader = hex("4b4e4b532d52435652010123456789ab4cde8f0123456789abcd03000000")
    static let recoveryFile = hex(
        "4b4e4b532d52435652010123456789ab4cde8f0123456789abcd03000000a0a1a2a3a4a5a6a7a8a9aaab06fcb5ac4a721aeb93ebeae3078e5721e11168c885b83ab70b4273436b4de6d15efb22c4fe0b13eec7db2c4a7a00af82"
    )

    static func hex(_ text: String) -> Data { KeyStoreHex.decode(text)! }
}

struct KeyStoreFormatsTests {
    @Test func theStoreTagIsTheFirstEightBytesOfTheHashOfTheSixteenRawBytes() {
        #expect(KeyStoreName.storeBytes(Vector.store) == Vector.storeBytes)
        #expect(KeyStoreName.storeID(Vector.storeBytes) == Vector.store)
        #expect(KeyStoreName.storeTag(Vector.store) == Vector.storeTag)
        #expect(KeyStoreName.storeTagHex(Vector.store) == "01c5ae875d885885")
        #expect(KeyStoreName.storeBytes("01234567-89AB-4CDE-8F01-23456789ABCD") == nil)
        #expect(KeyStoreName.storeBytes("0123456789ab4cde8f0123456789abcd") == nil)
    }

    @Test func aNewStoreIDIsAVersionFourVariantOneUUIDInLowerCase() {
        let id = KeyStoreName.newStoreID(KeyStoreEntropy { Data(repeating: 0xff, count: $0) })
        #expect(KeyStoreName.isStoreID(id) && id == "ffffffff-ffff-4fff-bfff-ffffffffffff")
        let zero = KeyStoreName.newStoreID(KeyStoreEntropy { Data(count: $0) })
        #expect(zero == "00000000-0000-4000-8000-000000000000")
    }

    @Test func aSealedFileHeaderIs78BytesInTheStatedLayout() {
        let header = KeyFileHeader.sealedOrCode(
            .sealed, store: Vector.storeBytes, generation: Vector.generation, keyID: Vector.keyID,
            publicKey: Vector.publicKey)
        #expect(header.encoded() == Vector.sealHeader)
        #expect(header.encoded().count == 78 && header.length == 78)
        #expect(KeyFileHeader.parse(Vector.sealHeader) == header)
        let code = KeyFileHeader.sealedOrCode(
            .code, store: Vector.storeBytes, generation: Vector.generation, keyID: Vector.keyID,
            publicKey: Vector.publicKey)
        #expect(code.encoded().prefix(9) == Data("KNKS-CODE".utf8))
        #expect(code.encoded().dropFirst(9) == Vector.sealHeader.dropFirst(9))
    }

    @Test func aRecoveryHeaderIs30BytesAndTheFileMatchesAnIndependentAESGCM() throws {
        let header = KeyFileHeader(kind: .recovery, store: Vector.storeBytes, generation: Vector.generation)
        #expect(header.encoded() == Vector.recoveryHeader && header.length == 30)
        let file = try KeyStoreRecoveryFile.file(
            master: Vector.master, code: Vector.code, store: Vector.storeBytes, generation: Vector.generation,
            nonce: Vector.nonce)
        #expect(file == Vector.recoveryFile)
        #expect(file.count == 30 + 12 + 32 + 16)
        #expect(KeyStoreRecoveryFile.open(file: file, code: Vector.code) == Vector.master)
    }

    @Test func theIdentityIsReadFromTheFirstBytesAlone() {
        #expect(
            KeyFileHeader.identity(of: Vector.sealHeader.prefix(30))
                == KeyFileHeader.Identity(kind: .sealed, store: Vector.store, generation: 3))
        #expect(
            KeyFileHeader.identity(of: Vector.recoveryHeader)
                == KeyFileHeader.Identity(kind: .recovery, store: Vector.store, generation: 3))
        #expect(KeyFileHeader.identity(of: Vector.sealHeader.prefix(29)) == nil)
        var other = Vector.sealHeader
        other[9] = 2
        #expect(KeyFileHeader.identity(of: other) == nil)
        other = Vector.sealHeader
        other[0] = 0x4c
        #expect(KeyFileHeader.identity(of: other) == nil)
        // A sealed header cut before the key id and digest does not parse whole.
        #expect(KeyFileHeader.parse(Vector.sealHeader.prefix(60)) == nil)
    }

    @Test func aRecoveryFileOpensOnlyWithItsCodeItsHeaderAndItsBytes() throws {
        let file = Vector.recoveryFile
        #expect(KeyStoreRecoveryFile.open(file: file, code: Vector.code) == Vector.master)
        var wrong = Vector.code
        wrong[14] ^= 1
        #expect(KeyStoreRecoveryFile.open(file: file, code: wrong) == nil)
        // The header is authenticated: another generation's header over the same body is refused.
        var moved = file
        moved[26] = 4
        #expect(KeyStoreRecoveryFile.open(file: moved, code: Vector.code) == nil)
        // Every other byte of the body counts: nonce, ciphertext and tag.
        for index in stride(from: 30, to: file.count, by: 7) {
            var damaged = file
            damaged[index] ^= 0x80
            #expect(KeyStoreRecoveryFile.open(file: damaged, code: Vector.code) == nil, "byte \(index)")
        }
        #expect(KeyStoreRecoveryFile.open(file: file.dropLast(), code: Vector.code) == nil)
        #expect(KeyStoreRecoveryFile.open(file: file + Data([0]), code: Vector.code) == nil)
        #expect(file.count == KeyStoreRecoveryFile.fileLength)
        #expect(KeyStoreRecoveryFile.open(file: Vector.sealHeader, code: Vector.code) == nil)
    }

    @Test func theRecoveryKeyAndTheEscrowKeyComeFromTheCodeWithDistinctInfoAndTheStoresSalt() {
        let key = KeyStoreRecoveryFile.recoveryKey(code: Vector.code, store: Vector.storeBytes, generation: Vector.generation)
        #expect(key.withUnsafeBytes { Data($0) } == Vector.recoveryKey)
        let other = KeyStoreRecoveryFile.recoveryKey(code: Vector.code, store: Vector.storeBytes, generation: 4)
        #expect(other.withUnsafeBytes { Data($0) } != Vector.recoveryKey)
        let escrow = KeyStoreRecoveryFile.escrowScalar(code: Vector.code, store: Vector.storeBytes, generation: Vector.generation)
        #expect(escrow?.counter == 0 && escrow?.scalar == Vector.escrowScalar)
        #expect(
            KeyStoreRecoveryFile.escrowPublicKey(code: Vector.code, store: Vector.storeBytes, generation: Vector.generation)
                == Vector.escrowPublic)
    }

    @Test func theEscrowScalarIsTheFirstCounterWhoseOutputIsBetweenOneAndTheOrderMinusOne() throws {
        func plusOne(_ data: Data) -> Data {
            var bytes = [UInt8](data)
            var index = bytes.count - 1
            while index >= 0 {
                bytes[index] &+= 1
                if bytes[index] != 0 { break }
                index -= 1
            }
            return Data(bytes)
        }
        func minusOne(_ data: Data) -> Data {
            var bytes = [UInt8](data)
            var index = bytes.count - 1
            while bytes[index] == 0 { bytes[index] = 0xff; index -= 1 }
            bytes[index] -= 1
            return Data(bytes)
        }
        let valid = Data(repeating: 0x11, count: 32)
        let order = KeyStoreRecoveryFile.order
        // Zero, the order, above it and all-ones are not scalars; the next one is.
        let candidates = [Data(count: 32), order, plusOne(order), Data(repeating: 0xff, count: 32), valid]
        let found = KeyStoreRecoveryFile.firstScalar { counter in candidates[Int(counter)] }
        #expect(found?.counter == 4 && found?.scalar == valid)
        // The ends are in: 1 and the order minus one.
        #expect(KeyStoreRecoveryFile.isValidScalar(Data(count: 31) + Data([1])))
        #expect(KeyStoreRecoveryFile.isValidScalar(minusOne(order)))
        #expect(!KeyStoreRecoveryFile.isValidScalar(order))
        #expect(!KeyStoreRecoveryFile.isValidScalar(Data(count: 32)))
        #expect(!KeyStoreRecoveryFile.isValidScalar(Data(count: 31)))
        // No counter gives one: the derivation fails (never, with a real hash).
        #expect(KeyStoreRecoveryFile.firstScalar { _ in Data(count: 32) } == nil)
    }

    @Test func theGuestsKeysDifferByLabelGenerationAndStore() {
        func key(_ label: KeyStoreGuestKeys.Label, master: Data = Vector.master, generation: UInt32 = Vector.generation, tag: Data = Vector.storeTag)
            -> Data
        {
            KeyStoreGuestKeys.derive(label, master: master, generation: generation, storeTag: tag)
        }
        #expect(key(.keymintRoot) == Vector.keymintRoot)
        #expect(key(.biometricAssert) == Vector.biometricAssert)
        #expect(key(.weaver) == Vector.weaver)
        #expect(key(.keymintRoot, generation: 4) != Vector.keymintRoot)
        #expect(key(.keymintRoot, tag: Data(repeating: 1, count: 8)) != Vector.keymintRoot)
        #expect(key(.keymintRoot, master: Data(repeating: 1, count: 32)) != Vector.keymintRoot)
    }

    @Test func fileNamesCarryTheStoreTagTheGenerationAndTheKeyID() {
        let sealed = KeyStoreName.sealedFile(
            storeTag: "01c5ae875d885885", generation: 3, keyID: String(repeating: "5", count: 32), fileID: "a1b2c3d4")
        #expect(sealed == "keystore-01c5ae875d885885-g3-55555555555555555555555555555555-a1b2c3d4.sealed")
        #expect(
            KeyStoreName.identity(ofFileNamed: sealed)
                == KeyStoreName.FileIdentity(
                    storeTag: "01c5ae875d885885", generation: 3, kind: .sealed, keyID: String(repeating: "5", count: 32),
                    fileID: "a1b2c3d4"))
        let code = KeyStoreName.codeFile(
            storeTag: "01c5ae875d885885", generation: 12, keyID: String(repeating: "5", count: 32), fileID: "a1b2c3d4")
        #expect(KeyStoreName.identity(ofFileNamed: code)?.kind == .code)
        let recovery = KeyStoreName.recoveryFile(storeTag: "01c5ae875d885885", generation: 3)
        #expect(recovery == "keystore-01c5ae875d885885-g3.recovery")
        #expect(KeyStoreName.identity(ofFileNamed: recovery)?.kind == .recovery)
        for bad in [
            "keystore-01c5ae875d885885-g0.recovery", "keystore-01c5ae875d885885-g03.recovery",
            "keystore-01C5AE875D885885-g3.recovery", "keystore-01c5ae875d88588-g3.recovery",
            "keystore-01c5ae875d885885-g3.sealed", "keystore.json", "keystore-journal.json",
            sealed + ".tmp-0123456789abcdef", "prefix-" + sealed,
        ] {
            #expect(KeyStoreName.identity(ofFileNamed: bad) == nil, "\(bad)")
        }
    }

    @Test func chipTagsStartWithTheStoresPrefixSoOneListingFindsAllOfThem() {
        let tag = KeyStoreName.chipTag(bundleID: "app.id", store: Vector.store, generation: 3, role: .seal, keyID: "abcd")
        #expect(tag == "app.id.keystore.\(Vector.store).g3.seal.abcd")
        #expect(tag.hasPrefix(KeyStoreName.chipPrefix(bundleID: "app.id", store: Vector.store)))
        #expect(!tag.hasPrefix(KeyStoreName.chipPrefix(bundleID: "app.id", store: "11111111-1111-4111-8111-111111111111")))
    }

    @Test func temporaryNamesAreOnlyWhatTheWritersMake() {
        let id = "0123456789abcdef"
        let key = KeyStoreName.sealedFile(
            storeTag: "01c5ae875d885885", generation: 1, keyID: String(repeating: "5", count: 32), fileID: "a1b2c3d4")
        for file in [
            "keystore.json", "keystore-journal.json", "keystore-tries.json", "instance.json", key,
            KeyStoreName.recoveryFile(storeTag: "01c5ae875d885885", generation: 1),
        ] {
            #expect(KeyStoreName.isTemporary(file + ".tmp-" + id), "\(file)")
            #expect(!KeyStoreName.isTemporary(file), "\(file)")
        }
        // A person's copy, a file of another writer, and a name that only looks like one.
        for name in [
            "data.img.tmp-" + id, "keystore-backup.tmp-" + id, "keystore.json.tmp-old", "instance.json.tmp-copy",
            "keystore.json.tmp-" + id + ".bak", "keystore.json.tmp-0123456789ABCDEF", "keystore.json.tmp-0123456789abcde",
            "keystore.json.tmp-" + id + "0", "instance.json.bak.tmp-" + id, "keystore-notes.txt.tmp-" + id,
            "my-keystore.json.tmp-" + id, key + "x.tmp-" + id,
        ] {
            #expect(!KeyStoreName.isTemporary(name), "\(name)")
        }
    }

    @Test func chipTagsAreReadBackWithTheirStoreGenerationRoleAndKeyID() {
        let keyID = String(repeating: "7", count: 32)
        let tag = KeyStoreName.chipTag(bundleID: "app.id", store: Vector.store, generation: 3, role: .pin, keyID: keyID)
        #expect(
            KeyStoreName.identity(ofChipTag: tag, bundleID: "app.id")
                == KeyStoreName.ChipTagIdentity(store: Vector.store, generation: 3, role: .pin, keyID: keyID))
        #expect(KeyStoreName.identity(ofChipTag: tag, bundleID: "other.id") == nil)
        #expect(KeyStoreName.identity(ofChipTag: tag, bundleID: "app") == nil)
        for bad in [
            "app.id.keystore.\(Vector.store).g0.pin.\(keyID)", "app.id.keystore.\(Vector.store).g3.face.\(keyID)",
            "app.id.keystore.\(Vector.store).g3.pin.abcd", "app.id.keystore.\(Vector.store).g3.pin.\(keyID)x",
            "app.id.keystore.not-a-store.g3.pin.\(keyID)", "x" + tag, tag + ".more",
        ] {
            #expect(KeyStoreName.identity(ofChipTag: bad, bundleID: "app.id") == nil, "\(bad)")
        }
    }

    @Test func eachFileIsReadWithinTheBoundItsFormatHas() {
        let key = KeyStoreName.sealedFile(
            storeTag: "01c5ae875d885885", generation: 1, keyID: String(repeating: "5", count: 32), fileID: "a1b2c3d4")
        #expect(KeyStoreName.readLimit(ofFileNamed: KeyStoreName.recoveryFile(storeTag: "01c5ae875d885885", generation: 1)) == 90)
        #expect(KeyStoreName.readLimit(ofFileNamed: key) == KeyStoreName.keyFileLimit)
        #expect(KeyStoreName.readLimit(ofFileNamed: key.replacingOccurrences(of: ".sealed", with: ".code")) == KeyStoreName.keyFileLimit)
        for json in [KeyStoreName.indexFile, KeyStoreName.journalFile, KeyStoreName.triesFile, InstanceFiles.stateFile] {
            #expect(KeyStoreName.readLimit(ofFileNamed: json) == KeyStoreName.metadataLimit)
        }
    }

    @Test func theIndexAndTheJournalRoundTripAndRefuseWhatIsNotOfTheirVersion() throws {
        var index = KeyStoreIndex.born(store: Vector.store)
        index.generations = [
            KeyStoreIndex.Generation(
                generation: 1, seal: .init(tag: "t.seal", publicKeySHA256: "aa"), pin: nil, code: nil, sealedFile: "s",
                codeFile: nil, recoveryFile: "r", escrowPublicKey: "04")
        ]
        #expect(KeyStoreIndex.decode(try index.encoded()) == index)
        var future = index
        future.version = 2
        #expect(KeyStoreIndex.decode(try future.encoded()) == nil)
        var beyond = index
        beyond.generations[0].generation = 2
        #expect(KeyStoreIndex.decode(try beyond.encoded()) == nil, "a generation not yet handed out")
        var twice = index
        twice.generations.append(index.generations[0])
        #expect(KeyStoreIndex.decode(try twice.encoded()) == nil)
        #expect(KeyStoreIndex.decode(Data("{}".utf8)) == nil)

        let journal = KeyStoreJournal(
            op: .reseal, id: "0123456789abcdef", store: Vector.store, generation: 1, owned: [.index, .file("a")],
            refs: [.chipKey("c")], retire: [.snapshot("x")], snapshot: .init(id: "i", name: "n"),
            target: index.generations[0], stores: [Vector.store])
        #expect(KeyStoreJournal.decode(try journal.encoded()) == journal)
        var other = journal
        other.schema = 2
        #expect(KeyStoreJournal.decode(try other.encoded()) == nil)
        other = journal
        other.id = "xyz"
        #expect(KeyStoreJournal.decode(try other.encoded()) == nil)
    }

    // MARK: Canonical metadata (R14)

    private enum Canon {
        static let bundle = "app.id"
        static let store = Vector.store
        static let other = "11111111-1111-4111-8111-111111111111"
        static var tag: String { KeyStoreName.storeTagHex(store)! }
        static var otherTag: String { KeyStoreName.storeTagHex(other)! }
        static let seal = String(repeating: "a", count: 32)
        static let pin = String(repeating: "b", count: 32)
        static let code = String(repeating: "c", count: 32)

        static func chip(_ role: ChipRole, id: String, store: String = Canon.store, generation: Int = 1, bundle: String = Canon.bundle) -> String {
            KeyStoreName.chipTag(bundleID: bundle, store: store, generation: generation, role: role, keyID: id)
        }

        static func sealed(tag: String = Canon.tag, generation: Int = 1, keyID: String = Canon.seal, fileID: String = "11111111") -> String {
            KeyStoreName.sealedFile(storeTag: tag, generation: generation, keyID: keyID, fileID: fileID)
        }

        static func codeFile(tag: String = Canon.tag, generation: Int = 1, keyID: String = Canon.code, fileID: String = "22222222") -> String {
            KeyStoreName.codeFile(storeTag: tag, generation: generation, keyID: keyID, fileID: fileID)
        }

        static func recovery(tag: String = Canon.tag, generation: Int = 1) -> String {
            KeyStoreName.recoveryFile(storeTag: tag, generation: generation)
        }

        static func generation(_ number: Int = 1) -> KeyStoreIndex.Generation {
            KeyStoreIndex.Generation(
                generation: number, seal: .init(tag: chip(.seal, id: seal, generation: number), publicKeySHA256: String(repeating: "ab", count: 32)),
                pin: .init(tag: chip(.pin, id: pin, generation: number), publicKeySHA256: String(repeating: "cd", count: 32)),
                code: .init(tag: chip(.code, id: code, generation: number), publicKeySHA256: String(repeating: "ef", count: 32)),
                sealedFile: sealed(generation: number), codeFile: codeFile(generation: number),
                recoveryFile: recovery(generation: number), escrowPublicKey: String(repeating: "04", count: 65))
        }

        static func index() -> KeyStoreIndex {
            KeyStoreIndex(store: store, nextGeneration: 2, generations: [generation()])
        }

        static let snapshot = "33333333-3333-4333-8333-333333333333"

        /// A lock of a new store, as the writer makes it: the index, the snapshot,
        /// a key of each role and a file of each kind.
        static func lock() -> KeyStoreJournal {
            KeyStoreJournal(
                op: .lock, id: "0123456789abcdef", store: store, generation: 1,
                owned: [
                    .index, .snapshot(snapshot), .chipKey(chip(.seal, id: seal)), .chipKey(chip(.pin, id: pin)),
                    .chipKey(chip(.code, id: code)), .file(sealed()), .file(codeFile()), .file(recovery()),
                ],
                refs: [], snapshot: .init(id: snapshot, name: "n"))
        }

        /// A lock of a store that has its keys: the snapshot is all it makes.
        static func relock() -> KeyStoreJournal {
            KeyStoreJournal(
                op: .lock, id: "0123456789abcdef", store: store, generation: 1, owned: [.snapshot(snapshot)],
                refs: [
                    .index, .chipKey(chip(.seal, id: seal)), .chipKey(chip(.pin, id: pin)), .chipKey(chip(.code, id: code)),
                    .file(sealed()), .file(codeFile()), .file(recovery()),
                ],
                snapshot: .init(id: snapshot, name: "n"))
        }

        /// A repair of the sealed file: a new file under the same key id, the old one retired.
        static func reseal() -> KeyStoreJournal {
            var target = generation()
            target.sealedFile = sealed(fileID: "44444444")
            return KeyStoreJournal(
                op: .reseal, id: "0123456789abcdef", store: store, generation: 1, owned: [.file(sealed(fileID: "44444444"))],
                refs: [
                    .file(recovery()), .chipKey(chip(.seal, id: seal)), .chipKey(chip(.pin, id: pin)),
                    .chipKey(chip(.code, id: code)), .file(codeFile()),
                ], retire: [.file(sealed())], target: target)
        }

        static func erase() -> KeyStoreJournal {
            KeyStoreJournal(op: .erase, id: "0123456789abcdef", store: nil, generation: 0, stores: [store, other])
        }
    }

    private func decodesIndex(_ index: KeyStoreIndex) throws -> Bool {
        KeyStoreIndex.decode(try index.encoded(), bundleID: Canon.bundle) != nil
    }

    private func decodesJournal(_ journal: KeyStoreJournal) throws -> Bool {
        KeyStoreJournal.decode(try journal.encoded(), bundleID: Canon.bundle) != nil
    }

    @Test func anIndexOfCanonicalNamesAndTagsOfItsOwnStoreIsRead() throws {
        #expect(try decodesIndex(Canon.index()))
        var rebuilt = Canon.index()
        rebuilt.generations[0].seal = nil
        rebuilt.generations[0].pin = nil
        rebuilt.generations[0].code = nil
        rebuilt.generations[0].sealedFile = nil
        rebuilt.generations[0].codeFile = nil
        #expect(try decodesIndex(rebuilt), "an index rebuilt from the recovery file has no roles or files yet")
    }

    @Test(arguments: [
        "recoveryOfAnotherStore", "recoveryOfAnotherGeneration", "recoveryNamedAsSealed", "recoveryNotAKeyFile",
        "sealedOfAnotherStore", "sealedOfAnotherGeneration", "sealedInTheCodeSlot", "sealedForAnotherKey",
        "codeForAnotherKey", "tagOfAnotherStore", "tagOfAnotherGeneration", "tagOfAnotherApp", "tagInAnotherRole",
        "digestNotHex", "digestTooShort", "digestEmpty", "escrowTooShort", "escrowNotHex",
    ])
    func anIndexWithAnInconsistentNameOrTagIsUnreadable(_ fault: String) throws {
        var index = Canon.index()
        switch fault {
        case "recoveryOfAnotherStore": index.generations[0].recoveryFile = Canon.recovery(tag: Canon.otherTag)
        case "recoveryOfAnotherGeneration": index.generations[0].recoveryFile = Canon.recovery(generation: 2)
        case "recoveryNamedAsSealed": index.generations[0].recoveryFile = Canon.sealed()
        case "recoveryNotAKeyFile": index.generations[0].recoveryFile = "../instance.json"
        case "sealedOfAnotherStore": index.generations[0].sealedFile = Canon.sealed(tag: Canon.otherTag)
        case "sealedOfAnotherGeneration": index.generations[0].sealedFile = Canon.sealed(generation: 2)
        case "sealedInTheCodeSlot": index.generations[0].codeFile = Canon.sealed()
        case "sealedForAnotherKey": index.generations[0].sealedFile = Canon.sealed(keyID: String(repeating: "9", count: 32))
        case "codeForAnotherKey": index.generations[0].codeFile = Canon.codeFile(keyID: String(repeating: "9", count: 32))
        case "tagOfAnotherStore": index.generations[0].seal?.tag = Canon.chip(.seal, id: Canon.seal, store: Canon.other)
        case "tagOfAnotherGeneration": index.generations[0].seal?.tag = Canon.chip(.seal, id: Canon.seal, generation: 2)
        case "tagOfAnotherApp": index.generations[0].seal?.tag = Canon.chip(.seal, id: Canon.seal, bundle: "other.id")
        case "tagInAnotherRole": index.generations[0].seal?.tag = Canon.chip(.pin, id: Canon.seal)
        case "digestNotHex": index.generations[0].pin?.publicKeySHA256 = String(repeating: "zz", count: 32)
        case "digestTooShort": index.generations[0].pin?.publicKeySHA256 = "abcd"
        case "digestEmpty": index.generations[0].pin?.publicKeySHA256 = ""
        case "escrowTooShort": index.generations[0].escrowPublicKey = "04"
        case "escrowNotHex": index.generations[0].escrowPublicKey = String(repeating: "zz", count: 65)
        default: Issue.record("unknown fault \(fault)")
        }
        #expect(try !decodesIndex(index), "\(fault)")
    }

    /// `$` matches before a final line break; no name here ends in one.
    @Test func aNameThatEndsInALineBreakIsNoNameTheWriterMade() throws {
        let recovery = Canon.recovery()
        let temporary = ".tmp-0123456789abcdef"
        #expect(KeyStoreName.identity(ofFileNamed: recovery) != nil)
        #expect(KeyStoreName.identity(ofFileNamed: recovery + "\n") == nil)
        #expect(KeyStoreName.identity(ofFileNamed: Canon.sealed() + "\n") == nil)
        #expect(KeyStoreName.isTemporary(recovery + temporary))
        #expect(!KeyStoreName.isTemporary(recovery + "\n" + temporary))
        #expect(!KeyStoreName.isTemporary(recovery + temporary + "\n"))
        #expect(KeyStoreName.isStoreID(Canon.store))
        #expect(!KeyStoreName.isStoreID(Canon.store + "\n"))
        let chip = Canon.chip(.seal, id: Canon.seal)
        #expect(KeyStoreName.identity(ofChipTag: chip, bundleID: Canon.bundle) != nil)
        #expect(KeyStoreName.identity(ofChipTag: chip + "\n", bundleID: Canon.bundle) == nil)
        #expect(SnapshotID(Canon.snapshot) != nil)
        #expect(SnapshotID(Canon.snapshot + "\n") == nil)
        var journal = Canon.erase()
        #expect(try decodesJournal(journal))
        journal.id += "\n"
        #expect(try !decodesJournal(journal))
    }

    @Test func journalsOfEachOperationAreReadWhenTheyAreWhatThatOperationMakes() throws {
        #expect(try decodesJournal(Canon.lock()))
        #expect(try decodesJournal(Canon.reseal()))
        #expect(try decodesJournal(Canon.erase()))
        #expect(try decodesJournal(Canon.relock()))
        var rebuilt = Canon.relock()
        rebuilt.refs = [.index, .file(Canon.recovery())]
        #expect(try decodesJournal(rebuilt), "a generation rebuilt from the recovery file has no keys or files yet")
        rebuilt.refs.append(.file(Canon.sealed()))
        rebuilt.refs.append(.chipKey(Canon.chip(.seal, id: Canon.seal)))
        #expect(try decodesJournal(rebuilt), "a generation whose code was never set has no code key or file")
        var placeholder = Canon.reseal()
        placeholder.target?.seal?.publicKeySHA256 = ""
        #expect(try decodesJournal(placeholder), "a re-seal's target has no digests until the keys exist")
    }

    @Test(arguments: [
        "lockRetires", "lockHasATarget", "lockHasNoSnapshotPlan", "lockPlanIsNotOwned", "lockOwnsTwoSnapshots",
        "lockPlanNotASnapshotID", "lockOwnsAFileOfAnotherStore", "lockOwnsAFileOfAnotherGeneration",
        "lockOwnsTheRecord", "lockOwnsAPathOutsideTheFolder", "lockOwnsAKeyOfAnotherStore", "lockOwnsAKeyOfAnotherApp",
        "lockOwnsTheSameObjectTwice", "lockOwnsWhatItRefersTo", "lockNamesStores", "lockHasNoStore", "lockGenerationZero",
        "lockStoreNotAStoreID", "lockOwnsNoPinKey", "lockOwnsTwoSealKeys", "lockOwnsNoRecoveryFile",
        "lockOwnsASealedFileForAnotherKey", "lockOwnsACodeFileForAnotherKey", "lockOfANewStoreUsesAFile",
        "lockOwnsTwoCodeFilesAndNoRecoveryFile", "lockOfASecondGenerationOwnsAWholeStore",
        "relockOwnsTheRecoveryFile", "relockUsesNoIndex", "relockUsesNoRecoveryFile", "relockOwnsAFile",
        "relockUsesTwoSealedFiles", "relockUsesTwoCodeFiles", "relockUsesTwoKeysOfARole",
        "resealHasASnapshot", "resealOwnsASnapshot", "resealHasNoTarget", "resealTargetOfAnotherGeneration",
        "resealTargetNotCanonical", "resealRetiresWhatTheTargetNames", "resealRetiresTheRecord", "resealRetiresTheIndex",
        "resealRetiresAFileOfAnotherStore", "resealRefersToASnapshot", "resealRetiresWhatItRefersTo",
        "resealRetiresWhatItOwns", "resealTargetNamesAKeyItDoesNotUse", "resealTargetNamesAFileItDoesNotUse",
        "resealOwnsTheRecoveryFile", "resealOwnsWhatTheTargetDoesNotName", "resealUsesWhatTheTargetDoesNotName",
        "eraseOwns", "eraseRefers", "eraseRetires", "eraseHasAStore", "eraseHasAGeneration", "eraseHasAPlan",
        "eraseHasATarget", "eraseNamesAnEmptyStore", "eraseNamesAStoreTwice", "eraseNamesAPrefix",
    ])
    func aJournalThatIsNotWhatItsOperationMakesIsUnreadable(_ fault: String) throws {
        var journal = fault.hasPrefix("lock") ? Canon.lock()
            : fault.hasPrefix("relock") ? Canon.relock() : fault.hasPrefix("reseal") ? Canon.reseal() : Canon.erase()
        switch fault {
        case "lockRetires": journal.retire = [.file(Canon.sealed(fileID: "55555555"))]
        case "lockHasATarget": journal.target = Canon.generation()
        case "lockHasNoSnapshotPlan": journal.snapshot = nil
        case "lockPlanIsNotOwned": journal.snapshot = .init(id: "44444444-4444-4444-8444-444444444444", name: "n")
        case "lockOwnsTwoSnapshots": journal.owned.append(.snapshot("44444444-4444-4444-8444-444444444444"))
        case "lockPlanNotASnapshotID": journal.snapshot = .init(id: "../x", name: "n")
        case "lockOwnsAFileOfAnotherStore": journal.owned.append(.file(Canon.sealed(tag: Canon.otherTag, fileID: "66666666")))
        case "lockOwnsAFileOfAnotherGeneration": journal.owned.append(.file(Canon.sealed(generation: 2, fileID: "66666666")))
        case "lockOwnsTheRecord": journal.owned.append(.file(InstanceFiles.stateFile))
        case "lockOwnsAPathOutsideTheFolder": journal.owned.append(.file("../" + Canon.sealed(fileID: "66666666")))
        case "lockOwnsAKeyOfAnotherStore": journal.owned.append(.chipKey(Canon.chip(.pin, id: Canon.pin, store: Canon.other)))
        case "lockOwnsAKeyOfAnotherApp": journal.owned.append(.chipKey(Canon.chip(.pin, id: Canon.pin, bundle: "other.id")))
        case "lockOwnsTheSameObjectTwice": journal.owned.append(.file(Canon.sealed()))
        case "lockOwnsWhatItRefersTo": journal.refs = [.file(Canon.recovery())]
        case "lockNamesStores": journal.stores = [Canon.store]
        case "lockHasNoStore": journal.store = nil
        case "lockGenerationZero": journal.generation = 0
        case "lockStoreNotAStoreID": journal.store = "x"
        case "lockOwnsNoPinKey": journal.owned.removeAll { $0 == .chipKey(Canon.chip(.pin, id: Canon.pin)) }
        case "lockOwnsTwoSealKeys":
            journal.owned.removeAll { $0 == .chipKey(Canon.chip(.pin, id: Canon.pin)) }
            journal.owned.append(.chipKey(Canon.chip(.seal, id: Canon.pin)))
        case "lockOwnsNoRecoveryFile": journal.owned.removeAll { $0 == .file(Canon.recovery()) }
        case "lockOwnsASealedFileForAnotherKey":
            journal.owned.removeAll { $0 == .file(Canon.sealed()) }
            journal.owned.append(.file(Canon.sealed(keyID: Canon.pin)))
        case "lockOwnsACodeFileForAnotherKey":
            journal.owned.removeAll { $0 == .file(Canon.codeFile()) }
            journal.owned.append(.file(Canon.codeFile(keyID: Canon.pin)))
        case "lockOfANewStoreUsesAFile": journal.refs = [.file(Canon.sealed(fileID: "55555555"))]
        case "lockOwnsTwoCodeFilesAndNoRecoveryFile":
            journal.owned.removeAll { $0 == .file(Canon.recovery()) }
            journal.owned.append(.file(Canon.codeFile(fileID: "55555555")))
        case "lockOfASecondGenerationOwnsAWholeStore":
            journal.generation = 2
            journal.owned = [
                .index, .snapshot(Canon.snapshot), .chipKey(Canon.chip(.seal, id: Canon.seal, generation: 2)),
                .chipKey(Canon.chip(.pin, id: Canon.pin, generation: 2)),
                .chipKey(Canon.chip(.code, id: Canon.code, generation: 2)), .file(Canon.sealed(generation: 2)),
                .file(Canon.codeFile(generation: 2)), .file(Canon.recovery(generation: 2)),
            ]
        case "relockOwnsTheRecoveryFile":
            journal.refs = [.index]
            journal.owned.append(.file(Canon.recovery()))
        case "relockUsesNoIndex": journal.refs.removeAll { $0 == .index }
        case "relockUsesNoRecoveryFile": journal.refs.removeAll { $0 == .file(Canon.recovery()) }
        case "relockOwnsAFile": journal.owned.append(.file(Canon.sealed(fileID: "55555555")))
        case "relockUsesTwoSealedFiles": journal.refs.append(.file(Canon.sealed(fileID: "55555555")))
        case "relockUsesTwoCodeFiles": journal.refs.append(.file(Canon.codeFile(fileID: "55555555")))
        case "relockUsesTwoKeysOfARole": journal.refs.append(.chipKey(Canon.chip(.seal, id: Canon.pin)))
        case "resealHasASnapshot": journal.snapshot = .init(id: "44444444-4444-4444-8444-444444444444", name: "n")
        case "resealOwnsASnapshot": journal.owned.append(.snapshot("44444444-4444-4444-8444-444444444444"))
        case "resealHasNoTarget": journal.target = nil
        case "resealTargetOfAnotherGeneration": journal.target = Canon.generation(2)
        case "resealTargetNotCanonical": journal.target?.recoveryFile = Canon.recovery(tag: Canon.otherTag)
        case "resealRetiresWhatTheTargetNames": journal.retire.append(.file(Canon.codeFile()))
        case "resealRetiresTheRecord": journal.retire.append(.file(InstanceFiles.stateFile))
        case "resealRetiresTheIndex": journal.retire.append(.index)
        case "resealRetiresAFileOfAnotherStore": journal.retire.append(.file(Canon.sealed(tag: Canon.otherTag, fileID: "66666666")))
        case "resealRefersToASnapshot": journal.refs.append(.snapshot("44444444-4444-4444-8444-444444444444"))
        case "resealRetiresWhatItRefersTo": journal.refs.append(.file(Canon.sealed()))
        case "resealRetiresWhatItOwns": journal.retire.append(.file(Canon.sealed(fileID: "44444444")))
        case "resealTargetNamesAKeyItDoesNotUse":
            journal.refs.removeAll { $0 == .chipKey(Canon.chip(.pin, id: Canon.pin)) }
        case "resealTargetNamesAFileItDoesNotUse": journal.refs.removeAll { $0 == .file(Canon.codeFile()) }
        case "resealOwnsTheRecoveryFile":
            journal.refs.removeAll { $0 == .file(Canon.recovery()) }
            journal.owned.append(.file(Canon.recovery()))
        case "resealOwnsWhatTheTargetDoesNotName": journal.owned.append(.file(Canon.sealed(fileID: "66666666")))
        case "resealUsesWhatTheTargetDoesNotName": journal.refs.append(.file(Canon.sealed(fileID: "66666666")))
        case "eraseOwns": journal.owned = [.file(Canon.sealed())]
        case "eraseRefers": journal.refs = [.file(Canon.sealed())]
        case "eraseRetires": journal.retire = [.file(Canon.sealed())]
        case "eraseHasAStore": journal.store = Canon.store
        case "eraseHasAGeneration": journal.generation = 1
        case "eraseHasAPlan": journal.snapshot = .init(id: "44444444-4444-4444-8444-444444444444", name: "n")
        case "eraseHasATarget": journal.target = Canon.generation()
        case "eraseNamesAnEmptyStore": journal.stores.append("")
        case "eraseNamesAStoreTwice": journal.stores.append(Canon.store)
        case "eraseNamesAPrefix": journal.stores.append("01234567")
        default: Issue.record("unknown fault \(fault)")
        }
        #expect(try !decodesJournal(journal), "\(fault)")
    }
}
