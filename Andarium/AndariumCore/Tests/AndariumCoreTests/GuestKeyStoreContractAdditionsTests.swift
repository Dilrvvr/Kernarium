// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// What the key store contract added to the fixture after d87ec0ef: RESULT on
/// the fingerprint port, the answers to OPEN and CHIP_* on 700, the EPOCH that
/// comes before a READY, and the Weaver record with its `recordlayout` line. The old
/// lines are pinned by the C++ cross-check (`keystore_protocol_tests.cpp`).
struct GuestKeyStoreContractAdditionsTests {
    private let golden = KeyStoreGolden.shared

    private func message(_ name: String) throws -> KeyStoreMessage {
        let frame = try golden.frame(name)
        return try KeyStoreCodec.decode(frame.bytes, from: frame.sender, on: frame.port)
    }

    private func result(_ name: String) throws -> KeyStoreResult {
        guard case .result(let result) = try message(name).frame else {
            Issue.record("\(name) is not a RESULT")
            return KeyStoreResult(status: .failed)
        }
        return result
    }

    // MARK: RESULT on the fingerprint port

    @Test func theFixtureHoldsTheAddedFramesOnTheirPorts() throws {
        let added: [(String, KeyStoreSender, UInt16)] = [
            ("epoch-first", .guest, 700), ("ready-keymint-epoch-2", .guest, 700), ("ack-ready-epoch-2", .host, 700),
            ("result-failed", .host, 703), ("result-throttle", .host, 703), ("result-temporary", .host, 703),
            ("result-chip-make", .host, 700), ("result-chip-sign", .host, 700), ("result-chip-agree", .host, 700),
            ("result-not-authenticated", .host, 700), ("result-invalidated", .host, 700),
            ("result-keymint-temporary", .host, 700), ("result-weaver-write", .host, 702),
            ("weaver-read-record", .guest, 702),
        ]
        for (name, sender, port) in added {
            let frame = try golden.frame(name)
            #expect(frame.sender == sender && frame.port == port, "\(name)")
        }
    }

    /// A sender is wired through the encoder that knows the port: the one that does not is the
    /// codec's own and the tests'. The test target imports the module `@testable`, so the access
    /// level is read from the source.
    @Test func theOnlyPublicEncoderTakesThePortTheFrameGoesTo() throws {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0 ..< 3 { url.deleteLastPathComponent() }
        let source = try String(contentsOf: url.appending(path: "Sources/AndariumCore/GuestKeyStoreProtocol.swift"), encoding: .utf8)
        let signatures = source.split(separator: "\n").filter { $0.contains("static func encode(") }.map {
            $0.trimmingCharacters(in: .whitespaces)
        }
        #expect(signatures == [
            "static func encode(_ frame: KeyStoreFrame, requestID: UInt32) throws -> [UInt8] {",
            "public static func encode(_ frame: KeyStoreFrame, requestID: UInt32, on port: UInt16) throws -> [UInt8] {",
        ])
    }

    @Test func aResultOnTheFingerprintPortCarriesOnlyFailedThrottleOrTemporary() throws {
        for raw in 0 ... 7 {
            let status = KeyStoreResult.Status(rawValue: UInt8(raw))!
            let frame = KeyStoreFrame.result(KeyStoreResult(status: status, timeoutMilliseconds: 5))
            let travels = [1, 3, 7].contains(raw)
            #expect(KeyStoreResult.onFingerprintPort.contains(status) == travels)
            // Encoded for the port, and read from it.
            let wire = try KeyStoreCodec.encode(frame, requestID: 4)
            if travels {
                #expect(try KeyStoreCodec.encode(frame, requestID: 4, on: 703) == wire)
                #expect(try KeyStoreCodec.decode(wire, from: .host, on: 703).frame == frame)
            } else {
                #expect(throws: KeyStoreWireError.badField("status")) { try KeyStoreCodec.encode(frame, requestID: 4, on: 703) }
                #expect(throws: KeyStoreWireError.badField("status")) { try KeyStoreCodec.decode(wire, from: .host, on: 703) }
                #expect(golden.read(wire, from: .host, on: 703) == .failure(.init(reason: "field")))
            }
            // Every status reads on the other two ports.
            for port: UInt16 in [700, 702] {
                #expect(try KeyStoreCodec.encode(frame, requestID: 4, on: port) == wire)
                #expect(try KeyStoreCodec.decode(wire, from: .host, on: port).frame == frame)
                #expect(golden.read(wire, from: .host, on: port) == .success(KeyStoreSummary.of(KeyStoreMessage(requestID: 4, frame: frame))))
            }
        }
        // The frame is the host's whatever the status, and it has no 704.
        let wire = try KeyStoreCodec.encode(.result(KeyStoreResult(status: .failed)), requestID: 4)
        #expect(throws: KeyStoreWireError.wrongSender(.result)) { try KeyStoreCodec.decode(wire, from: .guest, on: 703) }
        #expect(throws: KeyStoreWireError.wrongPort(.result, 704)) { try KeyStoreCodec.decode(wire, from: .host, on: 704) }
    }

    @Test func theAnswersToAnAuthAndAnEnrollAreTheFixturesThree() throws {
        let auth = try message("auth")
        let enroll = try message("enroll")
        let failed = try result("result-failed")
        #expect(failed == KeyStoreResult(status: .failed))
        #expect(try message("result-failed").requestID == auth.requestID)
        let throttle = try result("result-throttle")
        #expect(throttle == KeyStoreResult(status: .throttle, timeoutMilliseconds: 60000))
        #expect(try message("result-throttle").requestID == auth.requestID)
        #expect(try result("result-temporary") == KeyStoreResult(status: .temporary))
        #expect(try message("result-temporary").requestID == enroll.requestID)
    }

    // MARK: The answers on 700

    @Test func theAnswersToOpenAndChipRequestsEchoTheirRequestIDAndCarryTheirBody() throws {
        let answers: [(name: String, status: KeyStoreResult.Status, question: String, body: Int)] = [
            ("result-ok", .ok, "open", 32), ("result-chip-make", .ok, "chip-make", 65),
            ("result-chip-sign", .ok, "chip-sign", 70), ("result-chip-agree", .ok, "chip-agree", 32),
            ("result-cap", .cap, "chip-make", 0), ("result-not-authenticated", .notAuthenticated, "open", 0),
            ("result-invalidated", .invalidated, "chip-sign", 0), ("result-keymint-temporary", .temporary, "chip-make", 0),
        ]
        for answer in answers {
            let reply = try result(answer.name)
            #expect(reply.status == answer.status, "\(answer.name)")
            #expect(reply.body.count == answer.body, "\(answer.name)")
            #expect(try message(answer.name).requestID == message(answer.question).requestID, "\(answer.name)")
        }
        let key = try result("result-chip-make").body
        #expect(key.first == 0x04)
        let der = try result("result-chip-sign").body
        #expect(der.first == 0x30 && Int(der[1]) == der.count - 2 && der[2] == 0x02)
    }

    @Test func anEpochComesBeforeTheReadyOfTheSameCount() throws {
        #expect(try message("epoch-first").frame == .epoch(1))
        #expect(try message("ready-keymint").frame == .ready(.keyMint(epoch: 1)))
        #expect(try message("epoch").frame == .epoch(2))
        #expect(try message("ready-keymint-epoch-2").frame == .ready(.keyMint(epoch: 2)))
        #expect(try message("epoch-first").requestID < message("ready-keymint").requestID)
        #expect(try message("epoch").requestID < message("ready-keymint-epoch-2").requestID)
        #expect(try message("ack-ready-epoch-2").requestID == message("ready-keymint-epoch-2").requestID)
    }

    // MARK: The Weaver record

    private var record: [UInt8] { golden.records["weaver-record"] ?? [] }
    private var macKey: [UInt8] { golden.recordMACs["weaver-record"]?.token ?? [] }

    @Test func theGoldenRecordIsReadAsTheFixtureDescribesIt() throws {
        #expect(record.count == 316)
        #expect(golden.readRecord(record) == .success(try #require(golden.recordExpects["weaver-record"])))
        let (parsed, mac) = try KeyStoreWeaverRecord.parse(record)
        #expect(KeyStoreSummary.of(parsed, mac: mac) == golden.recordExpects["weaver-record"])
        #expect(try parsed.encoded(macKey: macKey) == record)
        #expect(mac == golden.recordMACs["weaver-record"]?.mac)
        #expect(try parsed.macInput() == golden.recordMACs["weaver-record"]?.input)
        #expect(KeyStoreWeaverRecord.isAuthentic(record, macKey: macKey))
    }

    @Test func theFramesThatCarryTheRecordCarryTheGoldenOne() throws {
        guard case .weaverRead(let read) = try message("weaver-read-record").frame else {
            Issue.record("not a WEAVER_READ"); return
        }
        #expect(read.record == record)
        #expect(try result("result-weaver-write").body == record)
        #expect(try message("result-weaver-write").requestID == message("weaver-write").requestID)
        guard case .weaverWrite(let write) = try message("weaver-write").frame else {
            Issue.record("not a WEAVER_WRITE"); return
        }
        #expect(read.slot == write.slot)
        #expect(KeyStoreWeaverRecord.Header.read(record)?.slot == write.slot)
    }

    @Test func theHeaderNamesTheStoreGenerationPinKeyAndSlotWelcomeAndTheWriteName() throws {
        let header = try #require(KeyStoreWeaverRecord.Header.read(record))
        guard case .welcome(let welcome) = try message("welcome-weaver").frame else {
            Issue.record("not a WELCOME"); return
        }
        #expect(header.storeTag == welcome.storeTag)
        #expect(header.generation == welcome.generation)
        #expect(header.pinKeyID == welcome.pinKeyID)
        #expect(header.slot == 5)
        #expect(KeyStoreWeaverRecord.Header.size == 41)
        // The guest reads nothing after the header.
        #expect(KeyStoreWeaverRecord.Header.read(Array(record.prefix(41))) == header)
        #expect(KeyStoreWeaverRecord.Header.read(Array(record.prefix(40))) == nil)
        var wrongMagic = record; wrongMagic[7] ^= 1
        #expect(KeyStoreWeaverRecord.Header.read(wrongMagic) == nil)
        var wrongVersion = record; wrongVersion[8] = 2
        #expect(KeyStoreWeaverRecord.Header.read(wrongVersion) == nil)
        wrongVersion[8] = 0
        #expect(KeyStoreWeaverRecord.Header.read(wrongVersion) == nil)
        // A record of another pin key: the same store and generation, another `pin` id.
        var foreign = record; foreign[21] ^= 1
        let other = try #require(KeyStoreWeaverRecord.Header.read(foreign))
        #expect(other.pinKeyID != welcome.pinKeyID && other.storeTag == welcome.storeTag)
    }

    @Test func aRecordIsAuthenticOnlyUnderItsKeyAndWithEveryByteAsIs() throws {
        for offset in 0 ..< record.count {
            var changed = record
            changed[offset] ^= 1
            #expect(!KeyStoreWeaverRecord.isAuthentic(changed, macKey: macKey), "byte \(offset)")
        }
        var other = macKey; other[0] ^= 1
        #expect(!KeyStoreWeaverRecord.isAuthentic(record, macKey: other))
        #expect(!KeyStoreWeaverRecord.isAuthentic(Array(record.dropLast()), macKey: macKey))
        #expect(!KeyStoreWeaverRecord.isAuthentic(record + [0], macKey: macKey))
        #expect(!KeyStoreWeaverRecord.isAuthentic([], macKey: macKey))
        #expect(!KeyStoreWeaverRecord.isAuthentic(Array(repeating: 0, count: 32), macKey: macKey))
    }

    @Test func theCodecAndTheLayoutReaderAgreeOnWhatARecordIs() throws {
        func agree(_ bytes: [UInt8], _ what: String, magicChanged: Bool = false) {
            let codec = (try? KeyStoreWeaverRecord.parse(bytes)) != nil
            let layout: Bool = if case .success = golden.readRecord(bytes) { true } else { false }
            // The layout does not say what the magic's bytes are; the codec and the header reader do.
            #expect(codec == (layout && !magicChanged), "\(what)")
        }
        for cut in 0 ..< record.count { agree(Array(record.prefix(cut)), "cut to \(cut)") }
        agree(record + [0], "a byte to spare")
        for offset in 0 ..< record.count {
            for flip: UInt8 in [0x01, 0x08, 0x80, 0xff] {
                var changed = record
                changed[offset] ^= flip
                agree(changed, "byte \(offset) xor \(flip)", magicChanged: offset < 8)
            }
        }
        // Lengths at the edge of the layout, with the bytes to match.
        for (count, fits) in [(16, false), (17, true), (271, true), (272, false)] {
            let parsed = try KeyStoreWeaverRecord.parse(record).record
            var edited = parsed
            edited.sealedValue = Array(repeating: 7, count: count)
            #expect(((try? edited.encoded(macKey: macKey)) != nil) == fits, "value \(count)")
            if fits { agree(try edited.encoded(macKey: macKey), "value \(count)") }
        }
        // The escrow's own limit is 4096, and the whole record's is 4096 too: what is left of it decides.
        let mostEscrow = KeyStoreWeaverRecord.maximumSize - (record.count - (try KeyStoreWeaverRecord.parse(record).record.escrow.count))
        for (count, fits) in [(0, false), (1, true), (mostEscrow, true), (mostEscrow + 1, false), (4096, false), (4097, false)] {
            var edited = try KeyStoreWeaverRecord.parse(record).record
            edited.escrow = Array(repeating: 9, count: count)
            #expect(((try? edited.encoded(macKey: macKey)) != nil) == fits, "escrow \(count)")
            if fits { agree(try edited.encoded(macKey: macKey), "escrow \(count)") }
        }
        // The same edges as bytes, which no encoder is in the way of: the layout reader and the codec
        // each take what fits and refuse the rest, and the layout's own numbers decide.
        func raw(value: Int, escrow: Int, version: UInt8 = 1) -> [UInt8] {
            let valueAt = KeyStoreWeaverRecord.Header.size + 2 + 16 + 12
            var bytes = Array(record[0 ..< valueAt])
            bytes[8] = version
            bytes += [UInt8(value & 0xff), UInt8(value >> 8)] + Array(repeating: 7, count: value)
            bytes += [UInt8(escrow & 0xff), UInt8(escrow >> 8)] + Array(repeating: 9, count: escrow)
            return bytes + Array(repeating: 0, count: 32)
        }
        for (value, fits) in [(0, false), (16, false), (17, true), (271, true), (272, false), (65535, false)] {
            let bytes = raw(value: value, escrow: 1)
            agree(bytes, "raw value \(value)")
            #expect(((try? KeyStoreWeaverRecord.parse(bytes)) != nil) == fits, "raw value \(value)")
        }
        for (escrow, fits) in [(0, false), (1, true), (3972, true), (3973, false), (4096, false), (4097, false), (65535, false)] {
            let bytes = raw(value: 17, escrow: escrow)
            agree(bytes, "raw escrow \(escrow)")
            #expect(((try? KeyStoreWeaverRecord.parse(bytes)) != nil) == fits, "raw escrow \(escrow)")
        }
        for (version, fits) in [(0 as UInt8, false), (1, true), (2, false), (255, false)] {
            let bytes = raw(value: 17, escrow: 1, version: version)
            agree(bytes, "raw version \(version)")
            #expect(((try? KeyStoreWeaverRecord.parse(bytes)) != nil) == fits, "raw version \(version)")
        }
    }

    @Test func theEncoderRefusesAFieldThatDoesNotFitTheRecordLayout() throws {
        let good = try KeyStoreWeaverRecord.parse(record).record
        func refused(_ what: String, _ change: (inout KeyStoreWeaverRecord) -> Void) {
            var edited = good
            change(&edited)
            #expect(throws: KeyStoreWireError.self, "\(what)") { try edited.encoded(macKey: macKey) }
        }
        refused("rounds 0") { $0.rounds = 0 }
        refused("tag 7") { $0.header.storeTag.removeLast() }
        refused("tag 9") { $0.header.storeTag.append(0) }
        refused("pin 15") { $0.header.pinKeyID.removeLast() }
        refused("nonce 15") { $0.nonce.removeLast() }
        refused("nonce 17") { $0.nonce.append(0) }
        refused("iv 11") { $0.iv.removeLast() }
        refused("iv 13") { $0.iv.append(0) }
        var one = good; one.rounds = 1
        _ = try one.encoded(macKey: macKey)
        var most = good; most.rounds = .max
        #expect(try KeyStoreWeaverRecord.parse(most.encoded(macKey: macKey)).record.rounds == .max)
    }

    /// The whole record, the MAC included, fits the 4096 bytes of the frame fields that carry it:
    /// written, parsed and carried.
    @Test func aRecordOfMoreThanTheFrameLimitIsRefusedWhereItIsWrittenAndWhereItIsParsed() throws {
        #expect(KeyStoreWeaverRecord.maximumSize == 4096)
        var edited = try KeyStoreWeaverRecord.parse(record).record
        edited.sealedValue = Array(repeating: 7, count: 17)
        // 17-byte value: the rest of the record is 107 bytes, so the escrow that makes 4096 is 3972.
        edited.escrow = Array(repeating: 9, count: 3972)
        let full = try edited.encoded(macKey: macKey)
        #expect(full.count == 4096)
        #expect(try KeyStoreWeaverRecord.parse(full).record == edited)
        #expect(KeyStoreWeaverRecord.isAuthentic(full, macKey: macKey))
        edited.escrow.append(9)
        #expect(throws: KeyStoreWireError.badField("record")) { try edited.encoded(macKey: macKey) }
        #expect(throws: KeyStoreWireError.badField("record")) { try edited.macInput() }
        // The same bytes, which no encoder is in the way of: the 4097th byte is a spare one at the end.
        #expect(throws: KeyStoreWireError.badField("record")) { try KeyStoreWeaverRecord.parse(full + [0]) }
        #expect(golden.readRecord(full) == .success(KeyStoreSummary.of(try KeyStoreWeaverRecord.parse(full).record, mac: Array(full.suffix(32)))))
        #expect(golden.readRecord(full + [0]) == .failure(.init(reason: "field")))
        // The frames that carry it take 4096 bytes and no more, the same limit.
        let slot = try #require(KeyStoreWeaverRecord.Header.read(record)?.slot)
        let key = [UInt8](repeating: 3, count: 8)
        let atLimit = KeyStoreFrame.weaverRead(KeyStoreWeaverRead(slot: slot, key: key, record: full))
        #expect(try KeyStoreCodec.decode(KeyStoreCodec.encode(atLimit, requestID: 5), from: .guest, on: 702).frame == atLimit)
        let over = KeyStoreFrame.weaverRead(KeyStoreWeaverRead(slot: slot, key: key, record: full + [0]))
        #expect(throws: KeyStoreWireError.self) { try KeyStoreCodec.encode(over, requestID: 5) }
    }

    @Test func theMACKeyIsTheOnlyThingTheRecordHoldsBackFromTheWire() throws {
        // The key is not in the record, and a record under one key is not authentic under another.
        let parsed = try KeyStoreWeaverRecord.parse(record).record
        var other = macKey; other[31] ^= 0x80
        let moved = try parsed.encoded(macKey: other)
        #expect(moved != record && moved.dropLast(32) == record.dropLast(32))
        #expect(KeyStoreWeaverRecord.isAuthentic(moved, macKey: other))
        #expect(!KeyStoreWeaverRecord.isAuthentic(moved, macKey: macKey))
        #expect(record.firstRange(of: macKey) == nil)
    }
}

private extension Array where Element == UInt8 {
    func firstRange(of needle: [UInt8]) -> Range<Int>? {
        guard needle.count <= count else { return nil }
        for start in 0 ... count - needle.count where Array(self[start ..< start + needle.count]) == needle {
            return start ..< start + needle.count
        }
        return nil
    }
}
