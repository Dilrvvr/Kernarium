// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// Tells whether a generation's randomness was drawn.
private final class Draws: @unchecked Sendable {
    var drawn = false
}

/// What a tag of a setup is made of, and the lives of the files that tag depends on.
@MainActor
struct BiometricPairingTests {
    private let secret = [UInt8](repeating: 0x11, count: 32)
    private let generation = [UInt8](repeating: 0x22, count: 32)
    private let nonce = [UInt8](repeating: 0x33, count: 32)
    private let domain: [UInt8] = [1, 2, 3, 4]

    private func binding(
        machine: String = "ordinary", generation: [UInt8]? = nil, user: UInt32 = 10, template: UInt32 = 5,
        nonce: [UInt8]? = nil
    ) -> PairingBinding {
        PairingBinding(
            machine: machine, generation: generation ?? self.generation, user: user, template: template,
            enrolmentNonce: nonce ?? self.nonce)
    }

    // MARK: The tag

    @Test func aTagIsThirtyTwoBytesAndTheSameForTheSameThings() {
        let tag = PairingTag.make(secret: secret, binding: binding(), domain: domain)
        #expect(tag.count == 32)
        #expect(tag == PairingTag.make(secret: secret, binding: binding(), domain: domain))
    }

    @Test func everyThingATagIsMadeOfChangesIt() {
        let base = PairingTag.make(secret: secret, binding: binding(), domain: domain)
        let variants: [(String, [UInt8])] = [
            (
                "secret",
                PairingTag.make(secret: [UInt8](repeating: 0x12, count: 32), binding: binding(), domain: domain)
            ),
            ("machine", PairingTag.make(secret: secret, binding: binding(machine: "other"), domain: domain)),
            (
                "generation",
                PairingTag.make(
                    secret: secret, binding: binding(generation: [UInt8](repeating: 0x23, count: 32)), domain: domain)
            ),
            ("user", PairingTag.make(secret: secret, binding: binding(user: 11), domain: domain)),
            ("template", PairingTag.make(secret: secret, binding: binding(template: 6), domain: domain)),
            (
                "nonce",
                PairingTag.make(
                    secret: secret, binding: binding(nonce: [UInt8](repeating: 0x34, count: 32)), domain: domain)
            ),
            ("faces", PairingTag.make(secret: secret, binding: binding(), domain: [1, 2, 3, 5])),
            ("faces' length", PairingTag.make(secret: secret, binding: binding(), domain: [1, 2, 3, 4, 0])),
        ]
        for (name, tag) in variants { #expect(tag != base, "\(name)") }
        #expect(Set(variants.map(\.1)).count == variants.count)
    }

    @Test func aByteMovedBetweenTwoFieldsIsAnotherTag() {
        // Without a length for each field these two would be the same message.
        let first = PairingTag.make(
            secret: secret, binding: binding(machine: "ab", generation: [0x63] + generation), domain: domain)
        let second = PairingTag.make(
            secret: secret, binding: binding(machine: "abc", generation: generation), domain: domain)
        #expect(first != second)
    }

    @Test func theTagIsTheHMACOfTheVersionedFieldsUnderTheSecret() throws {
        // A vector made without the machine's code: HMAC-SHA256 over each field as a 32-bit length and its bytes.
        let tag = PairingTag.make(secret: secret, binding: binding(), domain: domain)
        let harness = BiometricHarness()
        harness.secrets.set(.present(secret))
        #expect(harness.generations.ensure("ordinary") != nil)
        // Only the independent computation of the harness is of the same form: it must agree where it is
        // given the same facts.
        let again = harness.expectedTag(
            user: 10, template: 5, nonce: nonce, domain: domain)
        let stored = try #require(again)
        guard case .present(let storedGeneration) = harness.generations.read("ordinary") else {
            throw BiometricHarness.Unpaired()
        }
        #expect(
            stored
                == PairingTag.make(
                    secret: secret, binding: binding(generation: storedGeneration), domain: domain))
        #expect(tag.count == stored.count)
    }

    @Test func tagsAreComparedWholeAndByLength() {
        let tag = PairingTag.make(secret: secret, binding: binding(), domain: domain)
        #expect(PairingTag.equal(tag, tag))
        var last = tag
        last[31] ^= 1
        #expect(!PairingTag.equal(tag, last))
        var first = tag
        first[0] ^= 0x80
        #expect(!PairingTag.equal(tag, first))
        #expect(!PairingTag.equal(tag, Array(tag.dropLast())))
        #expect(!PairingTag.equal([], tag))
        #expect(PairingTag.equal([], []))
    }

    @Test func theKeyOfAMachineIsItsIdentifierAndTheOrdinaryOneHasAFixedName() {
        #expect(PairingMachine.key(nil) == "ordinary")
        let identifier = VirtualMachineID()
        #expect(PairingMachine.key(identifier) == identifier.rawValue)
        #expect(PairingMachine.key(VirtualMachineID()) != PairingMachine.key(identifier))
        #expect(PairingMachine.key(identifier) != "ordinary")
        #expect(PairingMachine.key(nil, instance: "trial") == "instance.trial")
        #expect(PairingMachine.key(nil, instance: "trial") != PairingMachine.key(nil))
        #expect(PairingMachine.key(identifier, instance: "trial") == identifier.rawValue)
    }

    // MARK: Generations

    private func folder() -> URL {
        FileManager.default.temporaryDirectory.appendingPathComponent("generations-\(UUID().uuidString)")
    }

    @Test func aGenerationIsMadeOnceAndEveryoneReadsTheSameOne() throws {
        let root = folder()
        defer { try? FileManager.default.removeItem(at: root) }
        let generations = PairingGenerations(root: root)
        #expect(generations.read("ordinary") == .absent)
        let first = try #require(generations.ensure("ordinary"))
        #expect(first.count == 32)
        #expect(generations.read("ordinary") == .present(first))
        #expect(generations.ensure("ordinary") == first)
        #expect(PairingGenerations(root: root).ensure("ordinary") == first, "another instance reads the same file")
    }

    @Test func eachMachineHasItsOwnGeneration() throws {
        let root = folder()
        defer { try? FileManager.default.removeItem(at: root) }
        let generations = PairingGenerations(root: root)
        let first = try #require(generations.ensure("ordinary"))
        let second = try #require(generations.ensure(VirtualMachineID().rawValue))
        #expect(first != second)
    }

    @Test func aRetiredGenerationIsReplacedByAnotherNeverReturned() throws {
        let root = folder()
        defer { try? FileManager.default.removeItem(at: root) }
        let generations = PairingGenerations(root: root)
        let first = try #require(generations.ensure("ordinary"))
        #expect(generations.retire("ordinary"))
        #expect(generations.read("ordinary") == .absent)
        #expect(generations.retire("ordinary"), "retiring what is not there is done")
        let second = try #require(generations.ensure("ordinary"))
        #expect(second != first)
    }

    @Test func aGenerationFileThatIsNotOneIsNeverReplaced() throws {
        let root = folder()
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        let url = root.appendingPathComponent("ordinary.generation")
        let wrongMagic = Data("XXXX".utf8) + Data(repeating: 1, count: 32)
        for content in [Data(), Data("AFG1".utf8), wrongMagic, Data("AFG1".utf8) + Data(repeating: 1, count: 33)] {
            try content.write(to: url)
            let draws = Draws()
            let generations = PairingGenerations(
                root: root,
                random: {
                    draws.drawn = true; return [UInt8](repeating: 9, count: 32)
                })
            #expect(generations.read("ordinary") == .unreadable)
            #expect(generations.ensure("ordinary") == nil)
            #expect(try Data(contentsOf: url) == content)
            #expect(!draws.drawn, "a file that is there is never answered by making another")
        }
        // A folder in its place is no generation either.
        try FileManager.default.removeItem(at: url)
        try FileManager.default.createDirectory(at: url, withIntermediateDirectories: false)
        #expect(PairingGenerations(root: root).read("ordinary") == .unreadable)
    }

    @Test func aGenerationThatCannotBeMadeIsNone() throws {
        // The folder cannot be made below a regular file.
        let file = FileManager.default.temporaryDirectory.appendingPathComponent("not-a-folder-\(UUID().uuidString)")
        try Data("x".utf8).write(to: file)
        defer { try? FileManager.default.removeItem(at: file) }
        #expect(PairingGenerations(root: file.appendingPathComponent("below")).ensure("ordinary") == nil)
        // A source of randomness that does not give 32 bytes makes none either.
        let root = folder()
        defer { try? FileManager.default.removeItem(at: root) }
        #expect(PairingGenerations(root: root, random: { [1, 2, 3] }).ensure("ordinary") == nil)
        #expect(PairingGenerations(root: root).read("ordinary") == .absent)
    }

    @Test func theFolderIsLeftOutOfBackupsAndNoStagedFileStaysBehind() throws {
        let root = folder()
        defer { try? FileManager.default.removeItem(at: root) }
        let generations = PairingGenerations(root: root)
        _ = try #require(generations.ensure("ordinary"))
        let excluded = try root.resourceValues(forKeys: [.isExcludedFromBackupKey]).isExcludedFromBackup
        #expect(excluded == true)
        let names = try FileManager.default.contentsOfDirectory(atPath: root.path)
        #expect(names == ["ordinary.generation"])
    }

    @Test func twoMakersAtOnceEndWithOneGeneration() async throws {
        let root = folder()
        defer { try? FileManager.default.removeItem(at: root) }
        let results = await withTaskGroup(of: [UInt8]?.self) { group in
            for _ in 0..<8 {
                group.addTask { PairingGenerations(root: root).ensure("ordinary") }
            }
            var all: [[UInt8]?] = []
            for await result in group { all.append(result) }
            return all
        }
        let made = results.compactMap { $0 }
        #expect(made.count == 8)
        #expect(Set(made.map { Data($0) }).count == 1, "every maker read the one that was moved into place")
        #expect(try FileManager.default.contentsOfDirectory(atPath: root.path) == ["ordinary.generation"])
    }
}
