// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation
import Testing
@testable import AndariumCore

/// The recovery code as it is written down and typed.
@Suite struct RecoveryCodeTests {
    /// The 24 symbols of a code as 5-bit values, and the code of 24 such values.
    private static func code(of values: [Int]) -> Data {
        var buffer = 0
        var bits = 0
        var bytes = Data()
        for value in values {
            buffer = (buffer << 5) | value
            bits += 5
            if bits >= 8 {
                bits -= 8
                bytes.append(UInt8((buffer >> bits) & 0xff))
                buffer &= (1 << bits) - 1
            }
        }
        return bytes
    }

    /// The 25 symbols of a code's text, as characters, without separators.
    private static func symbols(of values: [Int]) throws -> [Character] {
        Array(try #require(RecoveryCode.text(of: code(of: values))).filter { $0 != "-" })
    }

    @Test func aCodeIsFiveGroupsOfFiveSymbolsTheLastOfThemTheCheckSymbol() {
        // 24 symbols of 5 bits are the 15 bytes; the 25th is the weighted sum of the 24 over GF(32).
        #expect(RecoveryCode.text(of: Data(count: 15)) == "00000-00000-00000-00000-00000")
        #expect(RecoveryCode.text(of: Data(repeating: 0xff, count: 15)) == "ZZZZZ-ZZZZZ-ZZZZZ-ZZZZZ-ZZZZW")
        #expect(RecoveryCode.text(of: Data(0..<15)) == "000G4-0R40M-30E20-9185G-R38ED")
        #expect(RecoveryCode.text(of: Data(1..<16)) == "04106-1050R-3GG28-A1C60-T3GFZ")
        #expect(RecoveryCode.text(of: Data([0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd]))
            == "04HMA-SW9NF-6YY09-38NKR-KAYDC")
    }

    @Test func theCheckSymbolIsOneOfTheThirtyTwoAndTheWeightsAreTheDistinctPowersOfX() throws {
        // The last data symbol has weight x, so a lone value v there gives x * v in GF(32): the
        // value shifted left, and reduced by x^5 = x^2 + 1 when it leaves five bits
        // (16 -> 5, 31 -> 0b111110 ^ 0b100101 = 27).
        for (value, check) in [(0, 0), (1, 2), (2, 4), (15, 30), (16, 5), (17, 7), (31, 27)] {
            let code = Self.code(of: Array(repeating: 0, count: 23) + [value])
            #expect(RecoveryCode.checkSymbol(of: code) == RecoveryCode.symbols[check], "\(value)")
        }
        // A lone 1 in the first place gives its weight, x^24 = 30, written Y.
        #expect(RecoveryCode.checkSymbol(of: Self.code(of: [1] + Array(repeating: 0, count: 23))) == "Y")
        // Every check symbol is a symbol of the 32: none needs a second keyboard layer.
        let entropy = CountingEntropy(seed: 4).entropy
        for _ in 0 ..< 400 {
            let check = try #require(RecoveryCode.checkSymbol(of: entropy.bytes(15)))
            #expect(RecoveryCode.symbols.contains(check))
        }
        #expect(RecoveryCode.symbols.count == 32)
        for bad in ["*", "~", "$", "=", "U"] {
            #expect(throws: RecoveryCode.Fault.symbol) { try RecoveryCode.code(from: "00000-00000-00000-00000-0000" + bad) }
        }
        // U is no symbol of any place, and the check place takes the same symbols as the others.
        #expect(throws: RecoveryCode.Fault.symbol) { try RecoveryCode.code(from: "0000U-00000-00000-00000-00000") }
    }

    @Test func aCodeOfAnotherLengthHasNoText() {
        #expect(RecoveryCode.text(of: Data(count: 14)) == nil)
        #expect(RecoveryCode.text(of: Data(count: 16)) == nil)
        #expect(RecoveryCode.text(of: Data()) == nil)
        #expect(RecoveryCode.checkSymbol(of: Data(count: 16)) == nil)
    }

    @Test func everyCodeReadsBackFromItsText() throws {
        let entropy = CountingEntropy(seed: 3).entropy
        for _ in 0 ..< 300 {
            let code = entropy.bytes(15)
            let text = try #require(RecoveryCode.text(of: code))
            #expect(text.count == 29 && text.split(separator: "-").allSatisfy { $0.count == 5 } && text.split(separator: "-").count == 5)
            #expect(try RecoveryCode.code(from: text) == code)
        }
    }

    @Test func aTypedCodeMayBeInEitherCaseSeparatedAsTheWriterLikesAndConfusedLettersFold() throws {
        let code = Data(0..<15)
        let text = "000G4-0R40M-30E20-9185G-R38ED"
        #expect(try RecoveryCode.code(from: text.lowercased()) == code)
        #expect(try RecoveryCode.code(from: text.replacingOccurrences(of: "-", with: "")) == code)
        #expect(try RecoveryCode.code(from: text.replacingOccurrences(of: "-", with: " ")) == code)
        #expect(try RecoveryCode.code(from: "  " + text + "\n") == code)
        #expect(try RecoveryCode.code(from: text.replacingOccurrences(of: "-", with: "\u{2013}")) == code)
        #expect(try RecoveryCode.code(from: "000G4 - 0R40M 30E20-9185G R38ED") == code)
        // O reads as 0, I and L as 1.
        #expect(try RecoveryCode.code(from: "OOOG4-OR4OM-3OE2O-9l85G-R38ED") == code)
        #expect(try RecoveryCode.code(from: "0o0g4-0r4om-3oe2o-9I85g-r38ed") == code)
    }

    /// What a Japanese or Chinese keyboard may give for the same keys: width forms, the
    /// long-vowel mark and the minus sign for a hyphen.
    @Test func aCodeTypedOnAWideKeyboardReadsAsTheSameCode() throws {
        let code = Data(0..<15)
        for typed in [
            "０００Ｇ４－０Ｒ４０Ｍ－３０Ｅ２０－９１８５Ｇ－Ｒ３８ＥＤ", // full-width letters, digits and hyphen
            "000G4ー0R40Mー30E20ー9185Gー R38ED", // U+30FC between the groups
            "000G4\u{2212}0R40M\u{2212}30E20\u{2212}9185G\u{2212}R38ED", // U+2212
            "000G4\u{3000}0R40M\u{3000}30E20\u{3000}9185G\u{3000}R38ED", // ideographic spaces
            "ｏｏｏｇ４-ｏｒ４ｏｍ-３ｏｅ２ｏ-９ｌ８５ｇ-ｒ３８ｅｄ", // full-width lower case, o and l
        ] {
            #expect(try RecoveryCode.code(from: typed) == code, "\(typed.debugDescription)")
        }
        // Every dash of U+2010 to U+2015 is a separator, as the hyphen is.
        for dash in 0x2010 ... 0x2015 {
            let separator = String(UnicodeScalar(dash)!)
            #expect(try RecoveryCode.code(from: "000G4\(separator)0R40M\(separator)30E20\(separator)9185G\(separator)R38ED") == code)
        }
    }

    @Test func textThatIsNotTwentyFiveSymbolsIsOfTheWrongLength() {
        let text = "000G4-0R40M-30E20-9185G-R38ED"
        for typed in ["", "0", String(text.dropLast()), text + "0", text + "-0", "00000-00000-00000-00000-0000"] {
            #expect(throws: RecoveryCode.Fault.length, "\(typed)") { try RecoveryCode.code(from: typed) }
        }
    }

    @Test func aSymbolThatIsNoCrockfordSymbolIsRefused() {
        let text = "000G4-0R40M-30E20-9185G-R38ED"
        // "ı" has no mapping to an ASCII letter; "٣" is an Arabic-Indic digit, no width form of one.
        for bad in ["!", "é", "٣", "?", "/", "_", "\u{0}", "ı", "U", "*"] {
            let typed = bad + String(text.dropFirst())
            #expect(throws: RecoveryCode.Fault.symbol, "\(bad.debugDescription)") { try RecoveryCode.code(from: typed) }
        }
    }

    /// The check symbol's proof, over every place and every pair of symbols: what a wrong symbol or
    /// a swap changes does not depend on the other symbols, so each case is made with the others
    /// varied until all of its values are reached.
    @Test func everySingleSymbolSubstitutionAndEveryNeighbourSwapIsFoundByTheCheck() throws {
        func accepted(_ text: [Character]) -> Bool { (try? RecoveryCode.code(from: String(text))) != nil }
        let zero = Array(repeating: 0, count: 24)
        // Every substitution in each of the 24 places, whatever the symbol it replaces.
        for place in 0 ..< 24 {
            for was in 0 ..< 32 {
                var values = zero
                values[place] = was
                let text = try Self.symbols(of: values)
                #expect(accepted(text))
                for now in 0 ..< 32 where now != was {
                    var typed = text
                    typed[place] = RecoveryCode.symbols[now]
                    #expect(!accepted(typed), "place \(place): \(was) typed as \(now)")
                }
            }
        }
        // The check place: every one of the 32 checks, replaced by each of the other 31.
        for check in 0 ..< 32 {
            // The last data symbol has weight x, a bijection of the 32 values: it reaches every check.
            var found = false
            for last in 0 ..< 32 {
                var values = zero
                values[23] = last
                let text = try Self.symbols(of: values)
                guard text[24] == RecoveryCode.symbols[check] else { continue }
                found = true
                for now in 0 ..< 32 where RecoveryCode.symbols[now] != text[24] {
                    var typed = text
                    typed[24] = RecoveryCode.symbols[now]
                    #expect(!accepted(typed), "check \(check) typed as \(now)")
                }
            }
            #expect(found, "no code has the check \(check)")
        }
        // Two data neighbours that differ, swapped, in every pair of values and every place.
        for place in 0 ..< 23 {
            for first in 0 ..< 32 {
                for second in 0 ..< 32 where second != first {
                    var values = zero
                    values[place] = first
                    values[place + 1] = second
                    var typed = try Self.symbols(of: values)
                    typed.swapAt(place, place + 1)
                    #expect(!accepted(typed), "places \(place) and \(place + 1): \(first) and \(second)")
                }
            }
        }
        // The last data symbol and the check, swapped: the check is varied through the symbol before.
        for last in 0 ..< 32 {
            for before in 0 ..< 32 {
                var values = zero
                values[23] = last
                values[22] = before
                var typed = try Self.symbols(of: values)
                guard typed[23] != typed[24] else { continue }
                typed.swapAt(23, 24)
                #expect(!accepted(typed), "the last symbol \(last) and the check, with \(before) before them")
            }
        }
        #expect(throws: RecoveryCode.Fault.check) { try RecoveryCode.code(from: "000G4-0R40M-30E20-9185G-R38EE") }
    }
}

// MARK: The view, the state, T26 and the entry

private func ownIndex(_ directory: URL) -> KeyStoreIndex? {
    (try? Data(contentsOf: directory.appendingPathComponent(KeyStoreName.indexFile)))
        .flatMap { KeyStoreIndex.decode($0, bundleID: KeyStoreWorld.bundleID) }
}

private func writeIndex(_ index: KeyStoreIndex, to directory: URL) throws {
    try index.encoded().write(to: directory.appendingPathComponent(KeyStoreName.indexFile))
}

private func unlock(_ directory: URL) throws {
    var record = try #require(try InstanceFiles(directory: directory).readState())
    record.keyStore = nil
    try InstanceFiles(directory: directory).write(record)
}

/// What a store read of its storage, by name, from any thread.
private final class StorageTouches: @unchecked Sendable {
    private let lock = NSLock()
    private var names: [String] = []

    func note(_ name: String) {
        lock.lock()
        names.append(name)
        lock.unlock()
    }

    var all: [String] {
        lock.lock()
        defer { lock.unlock() }
        return names
    }
}

@Suite struct KeyStoreCodeViewTests {
    /// A locked disk, and the code that was made for it.
    private struct Disk {
        var world: KeyStoreWorld
        var code: Data
        var entry: KeyStoreIndex.Generation
        var codeTag: String { entry.code?.tag ?? "" }
        var codeFile: URL { world.directory.appendingPathComponent(entry.codeFile ?? "") }
        /// One store, so that what it draws goes on from call to call.
        var store: GuestKeyStore

        /// The state of the folder and the chip: a view changes none of it.
        var state: KeyStoreSnapshotState { KeyStoreSnapshotState(directory: world.directory, chip: world.chip) }
    }

    private func lockedDisk(seed: UInt8 = 1) async throws -> Disk {
        let world = try await KeyStoreWorld.make(seed: seed)
        try world.store.lock()
        let entry = try #require(ownIndex(world.directory)?.generations.first)
        let file = try Data(contentsOf: world.directory.appendingPathComponent(try #require(entry.codeFile)))
        let header = try #require(KeyFileHeader.parse(file))
        let plain = try world.chip.decryptAfterOwnerCheck(Data(file.dropFirst(header.length)), tag: try #require(entry.code).tag)
        let code = Data(plain.suffix(KeyStoreRecoveryFile.codeLength))
        // The owner's check of the set-up does not count: a test counts the views.
        world.chip.resetCounts()
        return Disk(world: world, code: code, entry: entry, store: world.plainStore())
    }

    /// The code file rewritten as the header it has and a body that is `plaintext` for the code key.
    private func rewrite(_ disk: Disk, plaintext: Data) throws {
        let file = try Data(contentsOf: disk.codeFile)
        let header = try #require(KeyFileHeader.parse(file))
        let publicKey = try #require(try disk.world.chip.publicKey(tag: disk.codeTag))
        try (file.prefix(header.length) + disk.world.chip.encrypt(plaintext, to: publicKey)).write(to: disk.codeFile)
    }

    private func headerHash(_ disk: Disk) throws -> Data {
        let file = try Data(contentsOf: disk.codeFile)
        let header = try #require(KeyFileHeader.parse(file))
        return Data(SHA256.hash(data: file.prefix(header.length)))
    }

    // MARK: A view

    @Test func aViewShowsTheCodeAfterOneFreshCheckOfTheOwnerForEachView() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        let before = disk.state
        let asked = disk.world.chip.ownerChecksAsked
        #expect(try disk.store.viewCode() == .code(disk.code))
        #expect(disk.world.chip.ownerChecksAsked == asked + 1)
        #expect(try disk.store.viewCode() == .code(disk.code))
        #expect(disk.world.chip.ownerChecksAsked == asked + 2)
        // Nothing was written, and the code never leaves as anything but the view's answer.
        #expect(disk.state == before)
        #expect(!disk.world.chip.tagCalls.contains("decrypt \(disk.codeTag)"))
    }

    @Test func theCodeKeyOpensNothingWithoutTheCheckOfTheOwner() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        let file = try Data(contentsOf: disk.codeFile)
        let header = try #require(KeyFileHeader.parse(file))
        // The stand-in is the chip's rule: the plain call does not open a `code` key.
        #expect(throws: ChipKeyError.failed(-25293)) {
            try disk.world.chip.decrypt(Data(file.dropFirst(header.length)), tag: disk.codeTag)
        }
        // And the owner's call opens nothing but a `code` key.
        let seal = try #require(ownIndex(disk.world.directory)?.generations.first?.seal)
        #expect(throws: ChipKeyError.failed(-50)) {
            try disk.world.chip.decryptAfterOwnerCheck(Data(file.dropFirst(header.length)), tag: seal.tag)
        }
    }

    @Test func aStartAndALockNeverUseTheCodeKey() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        try unlock(disk.world.directory)
        let asked = disk.world.chip.ownerChecksAsked
        let marked = disk.world.chip.tagCalls.count
        #expect(try disk.store.lockCase() == .reuse(generation: 1))
        #expect(try disk.store.codeKeyState() == nil)
        try disk.store.lock()
        #expect(try disk.store.codeKeyState() == .stored)
        #expect(try disk.store.reseal(code: disk.code).replaced.isEmpty)
        #expect(disk.world.chip.ownerChecksAsked == asked)
        // The only call that names the code key is the lookup of its public key.
        let named = disk.world.chip.tagCalls.dropFirst(marked).filter { $0.hasSuffix(disk.codeTag) }
        #expect(!named.isEmpty && named.allSatisfy { $0.hasPrefix("publicKey ") })
    }

    @Test func aDeviceThatCannotAskTheOwnerIsUnavailableAndNotAWrongAttempt() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        let before = disk.state
        disk.world.chip.answerOwnerChecks(with: .unavailable)
        #expect(try disk.store.viewCode() == .unavailable)
        #expect(disk.state == before)
        // The same view once the device can ask again.
        disk.world.chip.answerOwnerChecks(with: nil)
        #expect(try disk.store.viewCode() == .code(disk.code))
    }

    @Test func anOwnerWhoDeclinesTheCheckSeesNothingAndNothingIsChanged() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        let before = disk.state
        disk.world.chip.answerOwnerChecks(with: .cancelled)
        #expect(try disk.store.viewCode() == .cancelled)
        #expect(disk.state == before)
        // Declining is not unavailability, and neither is a problem with the file.
        #expect(try disk.store.codeKeyState() == .stored)
    }

    @Test func otherErrorsOfTheChipAreStatesOrAreThrown() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        disk.world.chip.fail("decryptAfterOwnerCheck", with: ChipKeyError.failed(-25293))
        #expect(try disk.store.viewCode() == .cannotShow(.doesNotOpen))
        disk.world.chip.fail("decryptAfterOwnerCheck", with: ChipKeyError.absent)
        #expect(try disk.store.viewCode() == .cannotShow(.keyAbsent))
        // The keychain is locked: nothing is known, nothing is said.
        disk.world.chip.fail("decryptAfterOwnerCheck", with: ChipKeyError.notYetAvailable)
        #expect(throws: ChipKeyError.notYetAvailable) { try disk.store.viewCode() }
        disk.world.chip.fail("publicKey", with: ChipKeyError.notYetAvailable)
        #expect(throws: ChipKeyError.notYetAvailable) { try disk.store.viewCode() }
        #expect(try disk.store.viewCode() == .code(disk.code))
    }

    // MARK: What needs no check comes first

    @Test func aCodeKeyThatIsNotHereIsT23AndNobodyIsAsked() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        try disk.world.chip.deleteKey(tag: disk.codeTag)
        let asked = disk.world.chip.ownerChecksAsked
        #expect(try disk.store.viewCode() == .cannotShow(.keyAbsent))
        #expect(try disk.store.codeKeyState() == .notStored(.keyAbsent))
        // Another key under the tag is not the key.
        _ = try disk.world.chip.makeKey(tag: disk.codeTag, role: .code)
        #expect(try disk.store.viewCode() == .cannotShow(.keyAbsent))
        #expect(try disk.store.codeKeyState() == .notStored(.keyAbsent))
        #expect(disk.world.chip.ownerChecksAsked == asked)
    }

    @Test func anIndexThatNamesNoCodeKeyIsT23TooAndNobodyIsAsked() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        var index = try #require(ownIndex(disk.world.directory))
        index.generations[0].code = nil
        try writeIndex(index, to: disk.world.directory)
        let asked = disk.world.chip.ownerChecksAsked
        #expect(try disk.store.viewCode() == .cannotShow(.keyAbsent))
        #expect(try disk.store.codeKeyState() == .notStored(.keyAbsent))
        #expect(disk.world.chip.ownerChecksAsked == asked)
    }

    @Test func aCodeFileThatIsMissingOrNotTheOneTheIndexNamesIsNotShownAndNobodyIsAsked() async throws {
        func broken(_ change: (inout Data) throws -> Void, expecting problem: KeyStoreCodeProblem, sourceLocation: SourceLocation = #_sourceLocation) async throws {
            let disk = try await lockedDisk()
            defer { disk.world.cleanUp() }
            var file = try Data(contentsOf: disk.codeFile)
            try change(&file)
            try file.write(to: disk.codeFile)
            let asked = disk.world.chip.ownerChecksAsked
            #expect(try disk.store.viewCode() == .cannotShow(problem), sourceLocation: sourceLocation)
            #expect(try disk.store.codeKeyState() == .notStored(problem), sourceLocation: sourceLocation)
            #expect(disk.world.chip.ownerChecksAsked == asked, sourceLocation: sourceLocation)
            #expect(!disk.world.chip.calls.contains("decryptAfterOwnerCheck"), sourceLocation: sourceLocation)
        }
        // The header: magic (a sealed file's), store, generation, key id, public key digest.
        try await broken({ $0.replaceSubrange(0 ..< 9, with: KeyFileKind.sealed.magic) }, expecting: .fileDamaged)
        try await broken({ $0[9] ^= 1 }, expecting: .fileDamaged)
        try await broken({ $0[12] ^= 1 }, expecting: .fileDamaged)
        try await broken({ $0[26] ^= 1 }, expecting: .fileDamaged)
        try await broken({ $0[32] ^= 1 }, expecting: .fileDamaged)
        try await broken({ $0[50] ^= 1 }, expecting: .fileDamaged)
        try await broken({ $0 = Data($0.prefix(KeyFileHeader.prefixLength + 16 + 31)) }, expecting: .fileDamaged)
        // Cut exactly where the header ends: no ciphertext, so no owner check for a file nothing can open.
        try await broken({ $0 = Data($0.prefix(KeyFileHeader.prefixLength + 16 + 32)) }, expecting: .fileDamaged)
        try await broken({ $0 = Data() }, expecting: .fileDamaged)
        try await broken({ $0 += Data(count: KeyStoreName.keyFileLimit) }, expecting: .fileDamaged)
    }

    @Test func aCodeFileThatIsGoneIsMissing() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        try FileManager.default.removeItem(at: disk.codeFile)
        let asked = disk.world.chip.ownerChecksAsked
        #expect(try disk.store.viewCode() == .cannotShow(.fileMissing))
        #expect(try disk.store.codeKeyState() == .notStored(.fileMissing))
        // An index that names no code file for a key that is here.
        var index = try #require(ownIndex(disk.world.directory))
        index.generations[0].codeFile = nil
        try writeIndex(index, to: disk.world.directory)
        #expect(try disk.store.viewCode() == .cannotShow(.fileMissing))
        #expect(disk.world.chip.ownerChecksAsked == asked)
    }

    @Test func aCodeFileOfAnotherGenerationOrStoreIsNotThisOnes() async throws {
        // The file of a store that is not the index's: the header names another store.
        let (first, second) = (try await lockedDisk(seed: 1), try await lockedDisk(seed: 2))
        defer { first.world.cleanUp(); second.world.cleanUp() }
        let theirs = try Data(contentsOf: second.codeFile)
        try theirs.write(to: first.codeFile)
        #expect(try first.store.viewCode() == .cannotShow(.fileDamaged))
        #expect(first.world.chip.ownerChecksAsked == 0)
    }

    // MARK: T21: the file opens and is not the code

    @Test func aFileThatTheKeyDoesNotOpenToTheFilesOwnPlaintextIsT21AfterTheCheck() async throws {
        // The body is cut off, one byte changed, of another length, or of another header's hash.
        func rewritten(_ make: (Disk) throws -> Void) async throws {
            let disk = try await lockedDisk()
            defer { disk.world.cleanUp() }
            try make(disk)
            let asked = disk.world.chip.ownerChecksAsked
            #expect(try disk.store.viewCode() == .cannotShow(.doesNotOpen))
            #expect(disk.world.chip.ownerChecksAsked == asked + 1)
            // A start would not have asked: the state is "stored" until the owner looks.
            #expect(try disk.store.codeKeyState() == .stored)
        }
        try await rewritten { disk in
            var file = try Data(contentsOf: disk.codeFile)
            file[file.count - 1] ^= 1
            try file.write(to: disk.codeFile)
        }
        try await rewritten { try rewrite($0, plaintext: headerHash($0) + Data(count: 14)) }
        try await rewritten { try rewrite($0, plaintext: headerHash($0) + Data(count: 16)) }
        try await rewritten { try rewrite($0, plaintext: Data(count: 32 + 15)) }
        try await rewritten { try rewrite($0, plaintext: Data(count: 10)) }
    }

    @Test func aCodeThatOpensNoRecoveryFileIsNeverShown() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        // The code file's hash is right and its code is another: nothing opens with it.
        var wrong = disk.code
        wrong[0] ^= 0x10
        try rewrite(disk, plaintext: headerHash(disk) + wrong)
        #expect(try disk.store.viewCode() == .cannotShow(.opensNothing))
        // The code is the right one and the generation's recovery file is gone.
        try rewrite(disk, plaintext: headerHash(disk) + disk.code)
        #expect(try disk.store.viewCode() == .code(disk.code))
        try FileManager.default.removeItem(at: disk.world.directory.appendingPathComponent(disk.entry.recoveryFile))
        #expect(try disk.store.viewCode() == .cannotShow(.opensNothing))
    }

    @Test func aRecoveryFileThatDoesNotOpenWithTheCodeIsNeverShownAsOneThatDoes() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        let url = disk.world.directory.appendingPathComponent(disk.entry.recoveryFile)
        var file = try Data(contentsOf: url)
        file[file.count - 1] ^= 1
        try file.write(to: url)
        // The code file is whole, the code is right, and the escrow key is the index's: the file is what is wrong.
        #expect(try disk.store.viewCode() == .cannotShow(.opensNothing))
        #expect(try disk.store.codeKeyState() == .stored)
    }

    @Test(arguments: [0, 1, 89, 91, 512, 513]) func aRecoveryFileOfAnotherLengthThanTheirsIsAsUnusableAsAnyOther(length: Int) async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        let url = disk.world.directory.appendingPathComponent(disk.entry.recoveryFile)
        let file = try Data(contentsOf: url)
        #expect(file.count == KeyStoreRecoveryFile.fileLength)
        try (length < file.count ? file.prefix(length) : file + Data(count: length - file.count)).write(to: url)
        // The code file is whole and opens: only the recovery file is wrong, whatever its length.
        let asked = disk.world.chip.ownerChecksAsked
        #expect(try disk.store.viewCode() == .cannotShow(.opensNothing))
        #expect(disk.world.chip.ownerChecksAsked == asked + 1)
        #expect(try disk.store.codeKeyState() == .stored)
    }

    @Test func anErrorOfTheDiskThatIsNotTheFilesLengthStillStopsTheView() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        var store = disk.store
        let name = disk.entry.recoveryFile
        // The header of the file reads as it does; the read of the whole file, at the bound of its
        // name and one byte more, is the one that fails.
        let whole = KeyStoreName.readLimit(ofFileNamed: name) + 1
        store.io.read = { url, count in
            if url.lastPathComponent == name, count == whole { throw POSIXError(.EIO) }
            return try SnapshotFileOperations.live.read(url, count)
        }
        // A file that cannot be read is not a file that is not a recovery file.
        #expect(throws: POSIXError.self) { try store.viewCode() }
    }

    @Test func aCodeThatOpensTheRecoveryFileButIsNotTheGenerationsEscrowIsNeverShown() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        var index = try #require(ownIndex(disk.world.directory))
        var other = disk.code
        other[0] ^= 1
        let store = try #require(KeyStoreName.storeBytes(index.store))
        let escrow = try #require(KeyStoreRecoveryFile.escrowPublicKey(code: other, store: store, generation: 1))
        index.generations[0].escrowPublicKey = KeyStoreHex.encode(escrow)
        try writeIndex(index, to: disk.world.directory)
        #expect(try disk.store.viewCode() == .cannotShow(.opensNothing))
        // The index's own escrow key restored: the same file shows its code.
        index.generations[0].escrowPublicKey = disk.entry.escrowPublicKey
        try writeIndex(index, to: disk.world.directory)
        #expect(try disk.store.viewCode() == .code(disk.code))
    }

    @Test func aKeyThatOpensTheFileToAnotherCodeIsNotShown() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        disk.world.chip.corruptDecrypts()
        #expect(try disk.store.viewCode() == .cannotShow(.opensNothing))
        disk.world.chip.corruptDecrypts(false)
        #expect(try disk.store.viewCode() == .code(disk.code))
    }

    // MARK: The state and the unlocked disk

    @Test func theStateIsNilWithoutALockedStoreAndAViewThereIsRefused() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        try unlock(disk.world.directory)
        #expect(try disk.store.codeKeyState() == nil)
        #expect(throws: KeyStoreError.notLocked) { try disk.store.viewCode() }
        #expect(KeyStoreError.notLocked.errorDescription == nil)
        #expect(disk.world.chip.ownerChecksAsked == 0)
    }

    @Test func aJournalThatIsThereStopsTheViewAndTheStateWhateverElseIsTrue() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        try Data("{}".utf8).write(to: disk.world.directory.appendingPathComponent(KeyStoreName.journalFile))
        #expect(throws: KeyStoreError.journalUnreadable) { try disk.store.viewCode() }
        #expect(throws: KeyStoreError.journalUnreadable) { try disk.store.codeKeyState() }
        #expect(disk.world.chip.ownerChecksAsked == 0)
    }

    @Test func aReSealThatWasKilledLeavesAJournalAndNoViewOrStateUntilRecoveryHasRun() async throws {
        let disk = try await movedDisk()
        defer { disk.world.cleanUp() }
        disk.world.kills.reset()
        _ = try disk.world.store.reseal(code: disk.code)
        disk.world.kills.captureNow()
        let commit = try #require(disk.world.kills.calls.lastIndex { $0.name == "rename" && $0.path.hasSuffix("/" + KeyStoreName.indexFile) })
        let restored = try disk.world.crashed(at: disk.world.kills.captures[commit], name: "view")
        defer { try? FileManager.default.removeItem(at: restored.directory) }
        #expect(throws: KeyStoreError.journalPending) { try restored.store.viewCode() }
        #expect(throws: KeyStoreError.journalPending) { try restored.store.codeKeyState() }
        _ = try restored.store.recover()
        #expect(try restored.store.codeKeyState() == nil)
    }

    @Test func aLockedDiskWhoseIndexIsLostOrNotItsStoresIsNotViewed() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        let index = try #require(ownIndex(disk.world.directory))
        // The record's generation is not in the index.
        var record = try #require(try InstanceFiles(directory: disk.world.directory).readState())
        record.keyStore = InstanceState.KeyStoreRecord(store: index.store, generation: 2)
        try InstanceFiles(directory: disk.world.directory).write(record)
        #expect(throws: KeyStoreError.damaged(KeyStoreName.indexFile)) { try disk.store.viewCode() }
        // The record names another store than the index does.
        record.keyStore = InstanceState.KeyStoreRecord(store: "00000000-0000-4000-8000-000000000000", generation: 1)
        try InstanceFiles(directory: disk.world.directory).write(record)
        #expect(throws: KeyStoreError.damaged(KeyStoreName.indexFile)) { try disk.store.viewCode() }
        #expect(throws: KeyStoreError.damaged(KeyStoreName.indexFile)) { try disk.store.codeKeyState() }
        try FileManager.default.removeItem(at: disk.world.directory.appendingPathComponent(KeyStoreName.indexFile))
        #expect(throws: KeyStoreError.indexLost) { try disk.store.viewCode() }
        #expect(throws: KeyStoreError.indexLost) { try disk.store.codeKeyState() }
    }

    // MARK: Entering the code

    @Test func aCodeEnteredAsTextStoresItAgainWhenTheCodeKeyIsGone() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        let oldCodeFile = try #require(disk.entry.codeFile)
        try disk.world.chip.deleteKey(tag: disk.codeTag)
        #expect(try disk.store.viewCode() == .cannotShow(.keyAbsent))
        let text = try #require(RecoveryCode.text(of: disk.code)).lowercased()
        let outcome = try disk.store.reseal(entering: text)
        #expect(outcome.replaced == [.code] && !outcome.codeNeedsPasscode && outcome.escrowScalar.count == 32)
        let entry = try #require(ownIndex(disk.world.directory)?.generations.first)
        #expect(entry.code?.tag != disk.entry.code?.tag && entry.codeFile != oldCodeFile)
        #expect(entry.seal == disk.entry.seal && entry.pin == disk.entry.pin && entry.sealedFile == disk.entry.sealedFile)
        #expect(!(try FileManager.default.contentsOfDirectory(atPath: disk.world.directory.path)).contains(oldCodeFile))
        #expect(try disk.store.codeKeyState() == .stored)
        #expect(try disk.store.viewCode() == .code(disk.code))
    }

    @Test func aCodeFileThatCannotBeShownIsStoredAgainByEnteringTheCodeWhereTheOptionsSayTheFileIsUnreadable() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        try Data(count: 120).write(to: disk.codeFile)
        #expect(try disk.store.viewCode() == .cannotShow(.fileDamaged))
        // Without the option the key is here, and there is nothing to replace.
        #expect(try disk.store.reseal(entering: try #require(RecoveryCode.text(of: disk.code))).replaced.isEmpty)
        let outcome = try disk.store.reseal(
            entering: try #require(RecoveryCode.text(of: disk.code)), options: KeyStoreResealOptions(codeFileUnreadable: true))
        #expect(outcome.replaced == [.code])
        #expect(try disk.store.viewCode() == .code(disk.code))
    }

    @Test func aMistypedCodeIsRefusedBeforeAnythingIsReadOrChanged() async throws {
        let disk = try await lockedDisk()
        defer { disk.world.cleanUp() }
        let before = disk.state
        let calls = disk.world.chip.calls.count
        // A store that notes every read of the storage and every listing of the folder.
        var store = disk.store
        let touched = StorageTouches()
        store.io.read = { url, count in
            touched.note("read " + url.lastPathComponent)
            return try SnapshotFileOperations.live.read(url, count)
        }
        store.io.list = { directory in
            touched.note("list")
            return try SnapshotFileOperations.live.list(directory)
        }
        var text = Array(try #require(RecoveryCode.text(of: disk.code)))
        text[0] = text[0] == "0" ? "1" : "0"
        #expect(throws: KeyStoreError.codeMistyped) { try store.reseal(entering: String(text)) }
        #expect(throws: KeyStoreError.codeMistyped) { try store.reseal(entering: "") }
        #expect(throws: KeyStoreError.codeMistyped) { try store.reseal(entering: "not a code at all, really") }
        #expect(disk.state == before && disk.world.chip.calls.count == calls)
        #expect(touched.all.isEmpty, "a typo read the storage: \(touched.all)")
        // The words are the existing ones: no screen text is added.
        #expect(KeyStoreError.codeMistyped.errorDescription == KeyStoreWords.wrongCode)
        // A code that is well formed and opens nothing is the wrong code.
        var other = disk.code
        other[5] ^= 0x40
        #expect(throws: KeyStoreError.wrongCode) { try store.reseal(entering: try #require(RecoveryCode.text(of: other))) }
        #expect(disk.state == before)
        // The same store does read for a code that is well formed: the count above is one that can be non-zero.
        #expect(!touched.all.isEmpty)
    }

    // MARK: T26: a device without a passcode

    /// The disk on a device that has none of its keys.
    private func movedDisk() async throws -> Disk {
        let disk = try await lockedDisk()
        for tag in disk.world.chip.tags { try disk.world.chip.deleteKey(tag: tag) }
        try unlock(disk.world.directory)
        return disk
    }

    @Test func aReSealWithoutAPasscodeSaysSoAndLeavesTheCodeAbsentAtEveryStartUntilThereIsOne() async throws {
        let disk = try await movedDisk()
        defer { disk.world.cleanUp() }
        let outcome = try disk.store.reseal(code: disk.code, options: KeyStoreResealOptions(passcodeSet: false))
        #expect(outcome.replaced == [.seal, .pin] && outcome.codeNeedsPasscode)
        #expect(disk.world.chip.tags.count == 2)
        // Each start sees it again, and a view says the key is not here.
        try disk.store.lock()
        for _ in 0 ..< 2 {
            #expect(try disk.store.codeKeyState() == .notStored(.keyAbsent))
            #expect(try disk.store.viewCode() == .cannotShow(.keyAbsent))
        }
        // The same entry once more, still without a passcode: nothing to replace, and it still says so.
        let again = try disk.store.reseal(code: disk.code, options: KeyStoreResealOptions(passcodeSet: false))
        #expect(again.replaced.isEmpty && again.codeNeedsPasscode)
        // With a passcode: the code key is made, and the state is stored.
        let repaired = try disk.store.reseal(code: disk.code)
        #expect(repaired.replaced == [.code] && !repaired.codeNeedsPasscode)
        #expect(try disk.store.codeKeyState() == .stored)
        #expect(try disk.store.viewCode() == .code(disk.code))
    }

    @Test func aDeviceWithAPasscodeOrWithTheCodeKeyAlreadyHereIsNotT26() async throws {
        let disk = try await movedDisk()
        defer { disk.world.cleanUp() }
        #expect(try !disk.store.reseal(code: disk.code).codeNeedsPasscode)
        // The code key is here: no passcode is needed for what is already made.
        let kept = try disk.store.reseal(code: disk.code, options: KeyStoreResealOptions(passcodeSet: false))
        #expect(kept.replaced.isEmpty && !kept.codeNeedsPasscode)
        // Seal and pin gone, the code key here, no passcode: only they are replaced, and it is not T26.
        let index = try #require(ownIndex(disk.world.directory)?.generations.first)
        try disk.world.chip.deleteKey(tag: try #require(index.seal).tag)
        try disk.world.chip.deleteKey(tag: try #require(index.pin).tag)
        let part = try disk.store.reseal(code: disk.code, options: KeyStoreResealOptions(passcodeSet: false))
        #expect(part.replaced == [.seal, .pin] && !part.codeNeedsPasscode)
        try disk.store.lock()
        #expect(try disk.store.viewCode() == .code(disk.code))
    }

    @Test func aCodeKeyThatIsHereWhoseFileCannotBeOpenedIsT26WhereNoPasscodeCanRepairIt() async throws {
        let disk = try await movedDisk()
        defer { disk.world.cleanUp() }
        // The code key is here (the chip kept it), its file is not a code file, and there is no passcode.
        _ = try disk.store.reseal(code: disk.code, options: KeyStoreResealOptions(passcodeSet: true))
        try Data(count: 120).write(to: disk.codeFile)
        let before = disk.state
        let outcome = try disk.store.reseal(
            code: disk.code, options: KeyStoreResealOptions(codeFileUnreadable: true, passcodeSet: false))
        #expect(outcome.replaced.isEmpty && outcome.codeNeedsPasscode)
        #expect(disk.state == before)
        // With a passcode the same entry repairs it, and nothing is asked for afterwards.
        let repaired = try disk.store.reseal(code: disk.code, options: KeyStoreResealOptions(codeFileUnreadable: true))
        #expect(repaired.replaced == [.code] && !repaired.codeNeedsPasscode)
        try disk.store.lock()
        #expect(try disk.store.viewCode() == .code(disk.code))
    }

    @Test func aReSealWithoutAPasscodeThatHasNothingToReplaceButTheCodeWritesNothing() async throws {
        let disk = try await movedDisk()
        defer { disk.world.cleanUp() }
        _ = try disk.store.reseal(code: disk.code, options: KeyStoreResealOptions(passcodeSet: false))
        disk.world.kills.reset()
        let before = disk.state
        let outcome = try disk.world.store.reseal(code: disk.code, options: KeyStoreResealOptions(passcodeSet: false))
        #expect(outcome.replaced.isEmpty && outcome.codeNeedsPasscode)
        #expect(disk.world.kills.calls.isEmpty && disk.state == before)
    }
}
