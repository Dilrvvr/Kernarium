// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The key store wire (`GuestKeyStoreProtocol.swift`) against the golden file in
/// `tests/unit/andarium/fixtures/keystore-golden.txt`, which the guest's builder
/// reads without Swift. The file's layouts are read by an independent reader
/// (`KeyStoreGolden.read`); the codec's typed values are compared with the
/// file's descriptions through a hand-written summary (`KeyStoreSummary`).
struct GuestKeyStoreProtocolTests {
    private let golden = KeyStoreGolden.shared

    private func bytes(_ count: Int, _ seed: UInt8 = 1) -> [UInt8] {
        (0 ..< count).map { UInt8(truncatingIfNeeded: Int(seed) &+ $0 &* 7) }
    }

    // MARK: The fixture is self-consistent

    @Test func theFixtureHoldsEveryKindOfFrameAndRejection() {
        #expect(golden.frames.count >= 45)
        #expect(golden.rejects.count >= 35)
        #expect(Set(golden.frames.map(\.name)).count == golden.frames.count)
        #expect(Set(golden.rejects.map(\.name)).count == golden.rejects.count)
        // Every reason the reject lines can state is stated by at least one.
        let reasons = Set(golden.rejects.map(\.reason))
        #expect(reasons == ["magic", "version", "reserved", "type", "size", "sender", "port", "field", "role"])
    }

    @Test func theFixturesOwnLayoutsReadEveryFrameAsDescribed() {
        for frame in golden.frames {
            #expect(golden.read(frame.bytes, from: frame.sender, on: frame.port) == .success(frame.expect), "\(frame.name)")
        }
    }

    @Test func theFixturesOwnLayoutsRefuseEveryRejectForItsReason() {
        for reject in golden.rejects {
            #expect(
                golden.read(reject.bytes, from: reject.sender, on: reject.port) == .failure(.init(reason: reject.reason)),
                "\(reject.name)")
        }
    }

    @Test func theFrameTypesAreTheFixturesTable() {
        #expect(golden.types.count == KeyStoreFrameType.allCases.count)
        for (name, code) in golden.types {
            let type = KeyStoreFrameType(rawValue: code)
            #expect(type != nil, "type \(name)")
            #expect(type.map(KeyStoreSummary.name) == name)
        }
    }

    @Test func theRoutesAreTheFixturesRoutes() {
        for type in KeyStoreFrameType.allCases {
            let name = KeyStoreSummary.name(type)
            for sender in [KeyStoreSender.guest, .host] {
                for port: UInt16 in [700, 702, 703, 704, 701, 5555] {
                    let fixture = golden.routes.contains { $0.type == name && $0.sender == sender && $0.ports.contains(port) }
                    let code = type.routes.contains { $0.sender == sender && $0.ports.contains(port) }
                    #expect(fixture == code, "\(name) \(sender) \(port)")
                }
            }
        }
    }

    @Test func theRolesOfThePortsAreTheFixturesRoles() {
        #expect(golden.portRoles == [700: 1, 702: 2, 703: 3])
        for role in KeyStoreRole.allCases {
            #expect(KeyStoreRole(port: role.port) == role)
            #expect(golden.portRoles[role.port] == role.rawValue)
        }
        #expect(KeyStoreRole(port: 704) == nil)
        #expect(KeyStoreRole(port: 701) == nil)
    }

    @Test func everyLayoutAndEveryTypeHasAFrameInTheFixture() {
        for (name, _) in golden.types {
            #expect(golden.frames.contains { $0.expect.hasPrefix(name + " ") }, "a frame of type \(name)")
        }
        for layout in golden.layouts {
            let used = golden.frames.contains { frame in
                frame.expect.hasPrefix(layout.type + " ") && frame.bytes.dropFirst(16).starts(with: layout.selector)
            }
            #expect(used, "a frame of layout \(layout.type) \(layout.selector)")
        }
    }

    // MARK: The codec reads and writes the fixture

    @Test func everyFixtureFrameIsDecodedAsDescribed() throws {
        for frame in golden.frames {
            let message = try KeyStoreCodec.decode(frame.bytes, from: frame.sender, on: frame.port)
            #expect(KeyStoreSummary.of(message) == frame.expect, "\(frame.name)")
        }
    }

    @Test func everyFixtureFrameIsEncodedByteForByte() throws {
        for frame in golden.frames {
            let message = try KeyStoreCodec.decode(frame.bytes, from: frame.sender, on: frame.port)
            #expect(try KeyStoreCodec.encode(message.frame, requestID: message.requestID) == frame.bytes, "\(frame.name)")
        }
    }

    @Test func everyRejectedFrameIsRefusedForItsReason() {
        for reject in golden.rejects {
            do {
                _ = try KeyStoreCodec.decode(reject.bytes, from: reject.sender, on: reject.port)
                Issue.record("\(reject.name) was accepted")
            } catch let error as KeyStoreWireError {
                #expect(error.reason == reject.reason, "\(reject.name): \(error)")
            } catch {
                Issue.record("\(reject.name): \(error)")
            }
        }
    }

    @Test func aFrameHoldsItsRequestIDAtTheExtremes() throws {
        for id: UInt32 in [0, 1, 0xff, 0x100, 0xffff_ffff] {
            let wire = try KeyStoreCodec.encode(.locked, requestID: id)
            #expect(wire.count == 16)
            #expect(try KeyStoreCodec.decode(wire, from: .host, on: 700) == KeyStoreMessage(requestID: id, frame: .locked))
        }
        // Little endian: the first byte of the id is the low one.
        #expect(try KeyStoreCodec.encode(.locked, requestID: 0x0102_0304)[8 ... 11] == [4, 3, 2, 1])
    }

    @Test func theFixturesNamedValuesAreWhatTheDesignSays() throws {
        let nonce = try golden.frame("nonce")
        #expect(try KeyStoreCodec.decode(nonce.bytes, from: .host, on: 700).frame == .nonce(Array(0xa0 ... 0xaf)))
        let bootstrap = try KeyStoreCodec.decode(try golden.frame("bootstrap").bytes, from: .host, on: 704)
        guard case .bootstrap(let value) = bootstrap.frame else { Issue.record("not a BOOTSTRAP"); return }
        #expect(value.bootID == Array(0x10 ... 0x1f))
        #expect(value.tokens.token(for: .keyMint) == Array(0x40 ... 0x5f))
        #expect(value.tokens.token(for: .weaver) == Array(0x60 ... 0x7f))
        #expect(value.tokens.token(for: .fingerprint) == Array(0x80 ... 0x9f))
        let deliver = try KeyStoreCodec.decode(try golden.frame("deliver").bytes, from: .host, on: 700)
        guard case .deliver(let delivery) = deliver.frame else { Issue.record("not a DELIVER"); return }
        #expect(delivery.storeTag == [0x53, 0x74, 0x30, 0x31, 0, 0, 0, 1])
        #expect(delivery.generation == 3)
        #expect(delivery.root == Array(0xc0 ... 0xdf))
        #expect(delivery.assertionKey == Array(0xe0 ... 0xff))
        #expect(delivery.classCBranch)
        #expect(delivery.bindings.map(\.kind) == [.bind, .any])
        let empty = try KeyStoreCodec.decode(try golden.frame("deliver-empty-set").bytes, from: .host, on: 700)
        guard case .deliver(let shipped) = empty.frame else { Issue.record("not a DELIVER"); return }
        #expect(!shipped.classCBranch && shipped.bindings.isEmpty)
    }

    // MARK: Routes, ports and roles

    @Test func anAckIsTheGuestsOnTheKeyMintPortAndTheHostsOnAnyHalPort() throws {
        let wire = try KeyStoreCodec.encode(.ack, requestID: 3)
        #expect(try KeyStoreCodec.decode(wire, from: .guest, on: 700).frame == .ack)
        for port: UInt16 in [700, 702, 703] {
            #expect(try KeyStoreCodec.decode(wire, from: .host, on: port).frame == .ack)
        }
        for port: UInt16 in [702, 703, 704] {
            #expect(throws: KeyStoreWireError.wrongPort(.ack, port)) { try KeyStoreCodec.decode(wire, from: .guest, on: port) }
        }
        #expect(throws: KeyStoreWireError.wrongPort(.ack, 704)) { try KeyStoreCodec.decode(wire, from: .host, on: 704) }
    }

    @Test func aRemoveTravelsOnTheFingerprintPortFromEitherSender() throws {
        let record = KeyStoreEnrolmentRecord(user: 11, enrolmentID: bytes(16), epoch: 4)
        let wire = try KeyStoreCodec.encode(.remove(record), requestID: 13)
        for sender in [KeyStoreSender.host, .guest] {
            #expect(try KeyStoreCodec.decode(wire, from: sender, on: 703).frame == .remove(record))
            for port: UInt16 in [700, 702, 704] {
                #expect(throws: KeyStoreWireError.wrongPort(.remove, port)) { try KeyStoreCodec.decode(wire, from: sender, on: port) }
            }
        }
    }

    @Test func aDeliveryNamesTheStoreAndGenerationItBelongsTo() throws {
        let delivery = KeyStoreDelivery(storeTag: bytes(8), generation: 7, root: bytes(32), assertionKey: bytes(32),
                                        classCBranch: false, bindings: [])
        let wire = try KeyStoreCodec.encode(.deliver(delivery), requestID: 1)
        #expect(Array(wire[16 ..< 24]) == bytes(8))
        #expect(Array(wire[24 ..< 28]) == [7, 0, 0, 0])
        guard case .deliver(let back) = try KeyStoreCodec.decode(wire, from: .host, on: 700).frame else {
            Issue.record("not a DELIVER"); return
        }
        #expect(back.storeTag == bytes(8) && back.generation == 7)
    }

    @Test func aHelloMustNameTheRoleThatOwnsThePort() throws {
        let proof = bytes(32)
        for role in KeyStoreRole.allCases {
            let wire = try KeyStoreCodec.encode(
                .hello(KeyStoreHello(role: role, bootID: bytes(16), proof: proof)), requestID: 1)
            for port in [700, 702, 703] as [UInt16] {
                if port == role.port {
                    _ = try KeyStoreCodec.decode(wire, from: .guest, on: port)
                } else {
                    #expect(throws: KeyStoreWireError.wrongRole(.hello)) { try KeyStoreCodec.decode(wire, from: .guest, on: port) }
                }
            }
        }
    }

    @Test func aStatusMustNameTheRoleThatOwnsThePort() throws {
        let census = try KeyStoreCodec.encode(.status(.weaverCensus(records: 1, foreign: [])), requestID: 1)
        #expect(throws: KeyStoreWireError.wrongRole(.status)) { try KeyStoreCodec.decode(census, from: .guest, on: 703) }
        _ = try KeyStoreCodec.decode(census, from: .guest, on: 702)
        let authenticator = try KeyStoreCodec.encode(.status(.authenticatorID(user: 1, id: 2)), requestID: 1)
        #expect(throws: KeyStoreWireError.wrongRole(.status)) { try KeyStoreCodec.decode(authenticator, from: .guest, on: 702) }
        _ = try KeyStoreCodec.decode(authenticator, from: .guest, on: 703)
    }

    // MARK: Sizes at the limits, and what the encoder refuses

    @Test func theLargestFramesRoundTrip() throws {
        let binding = KeyStoreBinding(kind: .bind, user: .max, bindingID: bytes(16), identifier: .max)
        let foreign = KeyStoreForeignRecord(slot: .max, sha256: bytes(32))
        let enrolment = KeyStoreEnrolmentRecord(user: .max, enrolmentID: bytes(16), epoch: .max)
        let frames: [(KeyStoreFrame, KeyStoreSender, UInt16)] = [
            (.deliver(KeyStoreDelivery(storeTag: bytes(8), generation: .max, root: bytes(32), assertionKey: bytes(32),
                                       classCBranch: true, bindings: Array(repeating: binding, count: 256))), .host, 700),
            (.bindings(Array(repeating: binding, count: 256)), .host, 700),
            (.ready(.weaver(records: .max, foreign: Array(repeating: foreign, count: 256))), .guest, 702),
            (.status(.weaverCensus(records: .max, foreign: Array(repeating: foreign, count: 256))), .guest, 702),
            (.ready(.fingerprint(enrolments: Array(repeating: enrolment, count: 64))), .guest, 703),
            (.ready(.keyMint(epoch: .max)), .guest, 700),
            (.epoch(.max), .guest, 700),
            (.pendingOp(KeyStorePendingOp(challenge: .max, keyRef: bytes(32), user: .max,
                                          secureIDs: Array(repeating: .max, count: 16), expiryMilliseconds: 600_000)), .guest, 700),
            (.weaverWrite(KeyStoreWeaverWrite(slot: .max, key: bytes(255), value: bytes(255))), .guest, 702),
            (.weaverRead(KeyStoreWeaverRead(slot: .max, key: bytes(255), record: bytes(4096))), .guest, 702),
            (.rekeyRecord(bytes(4096)), .guest, 702),
            (.rekeyReplace(bytes(4096)), .host, 702),
            (.result(KeyStoreResult(status: .temporary, timeoutMilliseconds: .max, body: bytes(4096))), .host, 700),
            (.chipAgree(KeyStoreChipAgree(keyID: bytes(16), peerPublicKey: bytes(256), challenge: .max)), .guest, 700),
            (.rekeyDone(.done(replaced: .max, skipped: .max, lost: .max)), .host, 702),
        ]
        for (frame, sender, port) in frames {
            let wire = try KeyStoreCodec.encode(frame, requestID: .max)
            #expect(wire.count <= KeyStoreWire.headerSize + KeyStoreWire.maximumPayload)
            #expect(try KeyStoreCodec.decode(wire, from: sender, on: port) == KeyStoreMessage(requestID: .max, frame: frame), "\(frame.type)")
        }
    }

    @Test func theSmallestFramesRoundTrip() throws {
        let frames: [(KeyStoreFrame, KeyStoreSender, UInt16)] = [
            (.deliver(KeyStoreDelivery(storeTag: bytes(8), generation: 0, root: bytes(32), assertionKey: bytes(32),
                                       classCBranch: false, bindings: [])), .host, 700),
            (.bindings([]), .host, 700),
            (.ready(.weaver(records: 0, foreign: [])), .guest, 702),
            (.ready(.fingerprint(enrolments: [])), .guest, 703),
            (.ready(.keyMint(epoch: 1)), .guest, 700),
            (.epoch(1), .guest, 700),
            (.pendingOp(KeyStorePendingOp(challenge: 0, keyRef: [1], user: 0, secureIDs: [0], expiryMilliseconds: 0)), .guest, 700),
            (.weaverWrite(KeyStoreWeaverWrite(slot: 0, key: [1], value: [2])), .guest, 702),
            (.weaverRead(KeyStoreWeaverRead(slot: 0, key: [1], record: [2])), .guest, 702),
            (.rekeyRecord([1]), .guest, 702),
            (.result(KeyStoreResult(status: .ok)), .host, 700),
            (.chipAgree(KeyStoreChipAgree(keyID: bytes(16), peerPublicKey: [1], challenge: 0)), .guest, 700),
            (.rekeyDone(.aborted), .host, 702),
            (.match(KeyStoreMatch(actionID: 0, bootID: bytes(16), epoch: 1, user: 0, enrolmentID: bytes(16), enrolmentEpoch: 0,
                                  authenticatorID: 0, secureID: 0, challenge: 0, keyRef: [], nonce: bytes(16),
                                  assertion: bytes(32))), .host, 703),
        ]
        for (frame, sender, port) in frames {
            let wire = try KeyStoreCodec.encode(frame, requestID: 0)
            #expect(try KeyStoreCodec.decode(wire, from: sender, on: port) == KeyStoreMessage(requestID: 0, frame: frame), "\(frame.type)")
        }
    }

    @Test func everyValueTheDesignNamesIsAKnownCase() throws {
        for status in 0...7 {
            let frame = KeyStoreFrame.result(KeyStoreResult(status: KeyStoreResult.Status(rawValue: UInt8(status))!))
            let wire = try KeyStoreCodec.encode(frame, requestID: 1)
            #expect(try KeyStoreCodec.decode(wire, from: .host, on: 700).frame == frame)
        }
        #expect(KeyStoreResult.Status(rawValue: 8) == nil)
        for face in 0...2 { #expect(KeyStoreFaceKind(rawValue: UInt8(face)) != nil) }
        #expect(KeyStoreFaceKind(rawValue: 3) == nil)
        #expect(KeyStoreBindingKind(rawValue: 0) == nil)
        #expect(KeyStoreBindingKind(rawValue: 3) == nil)
    }

    @Test func theEncoderRefusesAFieldThatDoesNotFitItsLayout() {
        let binding = KeyStoreBinding(kind: .bind, user: 1, bindingID: bytes(16), identifier: 2)
        let foreign = KeyStoreForeignRecord(slot: 1, sha256: bytes(32))
        let match = KeyStoreMatch(actionID: 1, bootID: bytes(16), epoch: 1, user: 1, enrolmentID: bytes(16), enrolmentEpoch: 1,
                                  authenticatorID: 1, secureID: 1, challenge: 1, keyRef: bytes(32), nonce: bytes(16),
                                  assertion: bytes(32))
        let pending = KeyStorePendingOp(challenge: 1, keyRef: bytes(32), user: 1, secureIDs: [1], expiryMilliseconds: 1)
        let open = KeyStoreOpen(sealedSecret: bytes(113), kind: .bind, user: 1, bindingID: bytes(16), challenge: 1, keyRef: bytes(32))
        let bad: [(String, KeyStoreFrame)] = [
            ("nonce 15", .nonce(bytes(15))),
            ("nonce 17", .nonce(bytes(17))),
            ("hello proof 31", .hello(KeyStoreHello(role: .keyMint, bootID: bytes(16), proof: bytes(31)))),
            ("hello boot 15", .hello(KeyStoreHello(role: .keyMint, bootID: bytes(15), proof: bytes(32)))),
            ("welcome tag 7", .welcome(KeyStoreWelcome(storeTag: bytes(7), generation: 1, epoch: 1, flags: 0, pinKeyID: bytes(16)))),
            ("welcome pin 15", .welcome(KeyStoreWelcome(storeTag: bytes(8), generation: 1, epoch: 1, flags: 0, pinKeyID: bytes(15)))),
            ("bootstrap token 31", .bootstrap(KeyStoreBootstrap(bootID: bytes(16), tokens: KeyStoreTokens(
                keyMint: bytes(32), weaver: bytes(31), fingerprint: bytes(32))))),
            ("deliver root 31", .deliver(KeyStoreDelivery(storeTag: bytes(8), generation: 1, root: bytes(31),
                                                          assertionKey: bytes(32), classCBranch: false, bindings: []))),
            ("deliver tag 7", .deliver(KeyStoreDelivery(storeTag: bytes(7), generation: 1, root: bytes(32),
                                                        assertionKey: bytes(32), classCBranch: false, bindings: []))),
            ("deliver 257 bindings", .deliver(KeyStoreDelivery(storeTag: bytes(8), generation: 1, root: bytes(32),
                                                                assertionKey: bytes(32), classCBranch: false,
                                                                bindings: Array(repeating: binding, count: 257)))),
            ("binding id 15", .bindings([KeyStoreBinding(kind: .any, user: 1, bindingID: bytes(15), identifier: 1)])),
            ("keymint ready epoch 0", .ready(.keyMint(epoch: 0))),
            ("weaver ready 257 foreign", .ready(.weaver(records: 1, foreign: Array(repeating: foreign, count: 257)))),
            ("foreign sha 31", .ready(.weaver(records: 1, foreign: [KeyStoreForeignRecord(slot: 1, sha256: bytes(31))]))),
            ("fingerprint ready 65", .ready(.fingerprint(enrolments: Array(
                repeating: KeyStoreEnrolmentRecord(user: 1, enrolmentID: bytes(16), epoch: 1), count: 65)))),
            ("epoch 0", .epoch(0)),
            ("pending ref empty", .pendingOp({ var p = pending; p.keyRef = []; return p }())),
            ("pending ref 33", .pendingOp({ var p = pending; p.keyRef = bytes(33); return p }())),
            ("pending no secure ids", .pendingOp({ var p = pending; p.secureIDs = []; return p }())),
            ("pending 17 secure ids", .pendingOp({ var p = pending; p.secureIDs = Array(repeating: 1, count: 17); return p }())),
            ("pending expiry 600001", .pendingOp({ var p = pending; p.expiryMilliseconds = 600_001; return p }())),
            ("open sealed 112", .open({ var o = open; o.sealedSecret = bytes(112); return o }())),
            ("open ref empty", .open({ var o = open; o.keyRef = []; return o }())),
            ("chip sign digest 31", .chipSign(KeyStoreChipSign(keyID: bytes(16), digest: bytes(31), challenge: 1))),
            ("chip agree peer empty", .chipAgree(KeyStoreChipAgree(keyID: bytes(16), peerPublicKey: [], challenge: 1))),
            ("chip agree peer 257", .chipAgree(KeyStoreChipAgree(keyID: bytes(16), peerPublicKey: bytes(257), challenge: 1))),
            ("chip make key 15", .chipMake(KeyStoreChipMake(keyID: bytes(15), face: .none, user: 0, bindingID: bytes(16)))),
            ("weaver write key empty", .weaverWrite(KeyStoreWeaverWrite(slot: 1, key: [], value: [1]))),
            ("weaver write value 256", .weaverWrite(KeyStoreWeaverWrite(slot: 1, key: [1], value: bytes(256)))),
            ("weaver read record empty", .weaverRead(KeyStoreWeaverRead(slot: 1, key: [1], record: []))),
            ("weaver read record 4097", .weaverRead(KeyStoreWeaverRead(slot: 1, key: [1], record: bytes(4097)))),
            ("rekey record empty", .rekeyRecord([])),
            ("rekey replace 4097", .rekeyReplace(bytes(4097))),
            ("rekey begin pin 15", .rekeyBegin(pinKeyID: bytes(15))),
            ("auth enrolment 17", .auth(KeyStoreAuth(user: 1, enrolmentID: bytes(17), epoch: 1, challenge: 1))),
            ("match epoch 0", .match({ var m = match; m.epoch = 0; return m }())),
            ("match ref 33", .match({ var m = match; m.keyRef = bytes(33); return m }())),
            ("match nonce 15", .match({ var m = match; m.nonce = bytes(15); return m }())),
            ("match assertion 31", .match({ var m = match; m.assertion = bytes(31); return m }())),
            ("result body 4097", .result(KeyStoreResult(status: .ok, body: bytes(4097)))),
            ("invalidated enrolment 15", .invalidated(KeyStoreEnrolmentRecord(user: 1, enrolmentID: bytes(15), epoch: 1))),
        ]
        for (name, frame) in bad {
            do {
                _ = try KeyStoreCodec.encode(frame, requestID: 1)
                Issue.record("\(name) was encoded")
            } catch let error as KeyStoreWireError {
                #expect(error.reason == "field", "\(name): \(error)")
            } catch {
                Issue.record("\(name): \(error)")
            }
        }
    }

    // MARK: The HELLO proof

    @Test func aHelloProofIsTheFixturesProof() throws {
        let bootID = Array(0x10 ... 0x1f) as [UInt8]
        let nonce = Array(0xa0 ... 0xaf) as [UInt8]
        for (name, role) in [("hello-keymint", KeyStoreRole.keyMint), ("hello-weaver", .weaver), ("hello-fingerprint", .fingerprint)] {
            let proof = try #require(golden.proofs[name])
            #expect(KeyStoreProof.helloInput(role: role, bootID: bootID, nonce: nonce) == proof.input)
            #expect(KeyStoreProof.hello(token: proof.token, role: role, bootID: bootID, nonce: nonce) == proof.mac)
            // The HELLO frame of the fixture carries that proof, and the host accepts it.
            let message = try KeyStoreCodec.decode(try golden.frame(name).bytes, from: .guest, on: role.port)
            guard case .hello(let hello) = message.frame else { Issue.record("not a HELLO"); continue }
            #expect(hello.proof == proof.mac)
            #expect(KeyStoreProof.verifyHello(token: proof.token, hello: hello, nonce: nonce))
        }
    }

    @Test func aHelloProofCoversTheLabelTheRoleThePortTheBootIDAndTheNonce() throws {
        let label = Array("kernarium ks hello v1".utf8)
        let proof = try #require(golden.proofs["hello-weaver"])
        // label, role (1), port 702 as 2 bytes little endian, boot id, nonce.
        #expect(Array(proof.input.prefix(label.count)) == label)
        #expect(proof.input[label.count] == 2)
        #expect(Array(proof.input[(label.count + 1) ... (label.count + 2)]) == [0xbe, 0x02])
        #expect(proof.input.count == label.count + 1 + 2 + 16 + 16)
    }

    @Test func aHelloProofFailsWhenAnythingItCoversChanges() throws {
        let token = Array(0x40 ... 0x5f) as [UInt8]
        let bootID = bytes(16, 3)
        let nonce = bytes(16, 5)
        let proof = KeyStoreProof.hello(token: token, role: .keyMint, bootID: bootID, nonce: nonce)
        let good = KeyStoreHello(role: .keyMint, bootID: bootID, proof: proof)
        #expect(KeyStoreProof.verifyHello(token: token, hello: good, nonce: nonce))
        // Another token, nonce, boot id or role.
        var otherToken = token; otherToken[0] ^= 1
        #expect(!KeyStoreProof.verifyHello(token: otherToken, hello: good, nonce: nonce))
        var otherNonce = nonce; otherNonce[15] ^= 1
        #expect(!KeyStoreProof.verifyHello(token: token, hello: good, nonce: otherNonce))
        var otherBoot = good; otherBoot.bootID[0] ^= 1
        #expect(!KeyStoreProof.verifyHello(token: token, hello: otherBoot, nonce: nonce))
        var otherRole = good; otherRole.role = .weaver
        #expect(!KeyStoreProof.verifyHello(token: token, hello: otherRole, nonce: nonce))
        // Every bit of the proof matters.
        for index in 0 ..< 32 {
            var flipped = good; flipped.proof[index] ^= 0x80
            #expect(!KeyStoreProof.verifyHello(token: token, hello: flipped, nonce: nonce), "byte \(index)")
        }
        // A role's proof is not another role's: the port is covered too.
        let weaver = KeyStoreProof.hello(token: token, role: .weaver, bootID: bootID, nonce: nonce)
        #expect(weaver != proof)
    }

    // MARK: The MATCH assertion

    @Test func theMatchAssertionIsTheFixturesAssertion() throws {
        for name in ["match", "match-no-operation"] {
            let vector = try #require(golden.assertions[name])
            let message = try KeyStoreCodec.decode(try golden.frame(name).bytes, from: .host, on: 703)
            guard case .match(let match) = message.frame else { Issue.record("not a MATCH"); continue }
            #expect(try match.assertionInput() == vector.input)
            #expect(try match.assertion(key: vector.token) == vector.mac)
            #expect(match.assertion == vector.mac)
            #expect(match.isAuthentic(key: vector.token))
            #expect(try match.signed(key: vector.token) == match)
        }
    }

    @Test func aMatchIsNotAuthenticWhenAnyFieldOrTheKeyChanges() throws {
        let vector = try #require(golden.assertions["match"])
        let message = try KeyStoreCodec.decode(try golden.frame("match").bytes, from: .host, on: 703)
        guard case .match(let match) = message.frame else { Issue.record("not a MATCH"); return }
        var changes: [(String, KeyStoreMatch)] = []
        func change(_ name: String, _ edit: (inout KeyStoreMatch) -> Void) {
            var copy = match
            edit(&copy)
            changes.append((name, copy))
        }
        change("action") { $0.actionID ^= 1 }
        change("boot") { $0.bootID[0] ^= 1 }
        change("epoch") { $0.epoch += 1 }
        change("user") { $0.user += 1 }
        change("enrolment") { $0.enrolmentID[15] ^= 1 }
        change("enrolment epoch") { $0.enrolmentEpoch += 1 }
        change("authenticator") { $0.authenticatorID ^= 1 }
        change("secure") { $0.secureID ^= 1 }
        change("challenge") { $0.challenge ^= 1 }
        change("ref") { $0.keyRef[0] ^= 1 }
        change("ref length") { $0.keyRef.removeLast() }
        change("nonce") { $0.nonce[0] ^= 1 }
        change("assertion") { $0.assertion[0] ^= 1 }
        for (name, copy) in changes {
            #expect(!copy.isAuthentic(key: vector.token), "\(name)")
        }
        var other = vector.token; other[0] ^= 1
        #expect(!match.isAuthentic(key: other))
        // A MATCH the encoder would refuse has no assertion at all.
        var epochZero = match; epochZero.epoch = 0
        #expect(!epochZero.isAuthentic(key: vector.token))
        #expect(throws: KeyStoreWireError.self) { try epochZero.signed(key: vector.token) }
    }

    // MARK: The stream

    private func groups() -> [(sender: KeyStoreSender, port: UInt16, frames: [KeyStoreGolden.Frame])] {
        var result: [(sender: KeyStoreSender, port: UInt16, frames: [KeyStoreGolden.Frame])] = []
        for frame in golden.frames {
            if let index = result.firstIndex(where: { $0.sender == frame.sender && $0.port == frame.port }) {
                result[index].frames.append(frame)
            } else {
                result.append((frame.sender, frame.port, [frame]))
            }
        }
        return result
    }

    @Test func aStreamYieldsTheSameFramesWhateverTheChunking() throws {
        for group in groups() {
            let expected = try group.frames.map { try KeyStoreCodec.decode($0.bytes, from: group.sender, on: group.port) }
            let all = group.frames.flatMap(\.bytes)
            for chunk in [1, 3, 15, 16, 17, 64, all.count] {
                var reader = KeyStoreFrameReader(sender: group.sender, port: group.port)
                var seen: [KeyStoreMessage] = []
                var index = 0
                while index < all.count {
                    reader.append(Array(all[index ..< min(index + chunk, all.count)]))
                    index += chunk
                    while let message = try reader.next() { seen.append(message) }
                }
                #expect(seen == expected, "port \(group.port) chunk \(chunk)")
                #expect(reader.bufferedCount == 0)
            }
        }
    }

    @Test func aStreamWaitsForTheRestOfAFrame() throws {
        let frame = try golden.frame("weaver-read")
        var reader = KeyStoreFrameReader(sender: .guest, port: 702)
        reader.append(Array(frame.bytes.prefix(15)))
        #expect(try reader.next() == nil)
        reader.append(Array(frame.bytes[15 ..< frame.bytes.count - 1]))
        #expect(try reader.next() == nil)
        #expect(reader.bufferedCount == frame.bytes.count - 1)
        reader.append([frame.bytes.last!])
        #expect(try reader.next() != nil)
        #expect(try reader.next() == nil)
    }

    @Test func aStreamRefusesABadHeaderWithoutWaitingForItsPayload() throws {
        // The header alone is enough: 16385 bytes are never waited for.
        let oversize = try golden.reject("length-over-maximum")
        var reader = KeyStoreFrameReader(sender: oversize.sender, port: oversize.port)
        reader.append(Array(oversize.bytes.prefix(16)))
        #expect(throws: KeyStoreWireError.badSize) { try reader.next() }
        for name in ["bad-magic", "bad-version", "reserved-set", "reserved-high-byte-set", "type-unknown"] {
            let reject = try golden.reject(name)
            var each = KeyStoreFrameReader(sender: reject.sender, port: reject.port)
            each.append(Array(reject.bytes.prefix(16)))
            do {
                _ = try each.next()
                Issue.record("\(name) was not refused at its header")
            } catch let error as KeyStoreWireError {
                #expect(error.reason == reject.reason, "\(name)")
            }
        }
    }

    @Test func theLargestPayloadAHeaderMayAnnounceIsSixteenKiB() {
        func frame(length: Int) -> [UInt8] {
            var bytes = Array("KNKS".utf8) + [1, KeyStoreFrameType.rekeyRecord.rawValue, 0, 0, 1, 0, 0, 0]
            bytes += [UInt8(length & 0xff), UInt8(length >> 8 & 0xff), UInt8(length >> 16 & 0xff), 0]
            return bytes + [UInt8](repeating: 0, count: length)
        }
        // At the limit the header is fine and the layout refuses the payload; over it the header is.
        for (length, reason) in [(16_384, "field"), (16_385, "size")] {
            do {
                _ = try KeyStoreCodec.decode(frame(length: length), from: .guest, on: 702)
                Issue.record("a payload of \(length) bytes was read")
            } catch let error as KeyStoreWireError {
                #expect(error.reason == reason, "\(length)")
            } catch {
                Issue.record("\(error)")
            }
        }
    }

    @Test func aStreamThatFailedStaysFailed() throws {
        let good = try golden.frame("rekey-skip")
        let wrongPort = try golden.reject("weaver-write-on-keymint-port")
        var reader = KeyStoreFrameReader(sender: .host, port: 702)
        reader.append(good.bytes)
        reader.append(wrongPort.bytes)
        reader.append(good.bytes)
        #expect(try reader.next()?.frame == .rekeySkip)
        #expect(throws: KeyStoreWireError.wrongSender(.weaverWrite)) { try reader.next() }
        // Nothing after a malformed frame can be trusted: the same error, and no more frames.
        reader.append(good.bytes)
        #expect(throws: KeyStoreWireError.wrongSender(.weaverWrite)) { try reader.next() }
        #expect(reader.bufferedCount == 0)
    }
}
