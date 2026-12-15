// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
@testable import AndariumCore

/// The key store wire's golden file (`tests/unit/andarium/fixtures/keystore-golden.txt`),
/// which the guest's builder reads without Swift, and a reader of its layouts
/// that is independent of the codec: what each frame says, field by field.
struct KeyStoreGolden: Sendable {
    struct Frame: Sendable {
        var name: String
        var sender: KeyStoreSender
        var port: UInt16
        var bytes: [UInt8]
        var expect: String
    }

    struct Reject: Sendable {
        var name: String
        var sender: KeyStoreSender
        var port: UInt16
        var reason: String
        var bytes: [UInt8]
    }

    struct Proof: Sendable {
        var token: [UInt8]
        var input: [UInt8]
        var mac: [UInt8]
    }

    struct Field: Sendable {
        enum Kind: Sendable {
            case uint(width: Int, allowed: Set<UInt64>?, minimum: UInt64?, maximum: UInt64?)
            case fixed(Int)
            case bytes(width: Int, range: ClosedRange<Int>)
            case list(width: Int, range: ClosedRange<Int>, item: [Field])
        }

        var name: String
        var kind: Kind
    }

    struct Layout: Sendable {
        var type: String
        var selector: [UInt8]
        var fields: [Field]
    }

    var types: [(name: String, code: UInt8)] = []
    var portRoles: [UInt16: UInt8] = [:]
    var routes: [(type: String, sender: KeyStoreSender, ports: [UInt16])] = []
    var layouts: [Layout] = []
    var frames: [Frame] = []
    var rejects: [Reject] = []
    var proofs: [String: Proof] = [:]
    var assertions: [String: Proof] = [:]
    /// `recordlayout weaver_record v1`, which is no frame's layout, and the golden record read with it.
    var recordLayout: [Field] = []
    var records: [String: [UInt8]] = [:]
    var recordExpects: [String: String] = [:]
    var recordMACs: [String: Proof] = [:]

    struct Malformed: Error { var line: String }
    struct Missing: Error { var name: String }

    static let shared: KeyStoreGolden = {
        do { return try load() } catch { fatalError("keystore-golden.txt: \(error)") }
    }()

    static var url: URL {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        return url.appending(path: "tests/unit/andarium/fixtures/keystore-golden.txt")
    }

    func frame(_ name: String) throws -> Frame {
        guard let frame = frames.first(where: { $0.name == name }) else { throw Missing(name: name) }
        return frame
    }

    func reject(_ name: String) throws -> Reject {
        guard let reject = rejects.first(where: { $0.name == name }) else { throw Missing(name: name) }
        return reject
    }

    func type(code: UInt8) -> String? { types.first { $0.code == code }?.name }

    // MARK: Reading the file

    private static func hexBytes(_ text: Substring) throws -> [UInt8] {
        try text.split(separator: " ").map {
            guard let byte = UInt8($0, radix: 16) else { throw Malformed(line: String($0)) }
            return byte
        }
    }

    private static func compactHex(_ text: String) throws -> [UInt8] {
        guard text.count % 2 == 0 else { throw Malformed(line: text) }
        var bytes: [UInt8] = []
        var index = text.startIndex
        while index < text.endIndex {
            let next = text.index(index, offsetBy: 2)
            guard let byte = UInt8(text[index ..< next], radix: 16) else { throw Malformed(line: text) }
            bytes.append(byte)
            index = next
        }
        return bytes
    }

    private static func sender(_ text: Substring) throws -> KeyStoreSender {
        switch text {
        case "guest": .guest
        case "host": .host
        default: throw Malformed(line: String(text))
        }
    }

    private static func pairs(_ text: Substring) throws -> [String: [UInt8]] {
        var result: [String: [UInt8]] = [:]
        for part in text.split(separator: " ") {
            let sides = part.split(separator: "=", maxSplits: 1)
            guard sides.count == 2 else { throw Malformed(line: String(part)) }
            result[String(sides[0])] = try compactHex(String(sides[1]))
        }
        return result
    }

    static func load() throws -> KeyStoreGolden {
        let text = try String(contentsOf: url, encoding: .utf8)
        var golden = KeyStoreGolden()
        var expects: [String: String] = [:]
        var pending: [(name: String, sender: KeyStoreSender, port: UInt16, bytes: [UInt8])] = []
        let known: Set<Substring> = [
            "type", "portrole", "route", "layout", "frame", "expect", "reject", "proof", "assertion",
            "recordlayout", "record", "recordexpect", "recordmac",
        ]
        for line in text.split(separator: "\n") where !line.hasPrefix("#") && !line.isEmpty {
            // An entry this reader does not know is ignored: the file may grow.
            guard known.contains(line.prefix { $0 != " " && $0 != ":" }) else { continue }
            guard let colon = line.firstIndex(of: ":") else { throw Malformed(line: String(line)) }
            let head = line[..<colon].split(separator: " ")
            let rest = line[line.index(after: colon)...].drop { $0 == " " }
            switch head.first {
            case "type":
                golden.types.append((String(head[1]), try hexBytes(rest)[0]))
            case "portrole":
                golden.portRoles[UInt16(head[1])!] = UInt8(rest)!
            case "route":
                let parts = rest.split(separator: " ")
                golden.routes.append((String(head[1]), try sender(parts[0]), parts[1].split(separator: ",").map { UInt16($0)! }))
            case "recordlayout":
                // The record is no frame: its own line kind, a name and a version label, then the fields of a layout.
                guard head.count == 3, head[1] == "weaver_record", head[2] == "v1", golden.recordLayout.isEmpty else {
                    throw Malformed(line: String(line))
                }
                golden.recordLayout = try parseFields(rest)
            case "layout":
                let selector = head[2] == "-" ? [] : try compactHex(String(head[2]))
                golden.layouts.append(Layout(type: String(head[1]), selector: selector, fields: try parseFields(rest)))
            case "frame":
                pending.append((String(head[1]), try sender(head[2]), UInt16(head[3])!, try hexBytes(rest)))
            case "expect":
                expects[String(head[1])] = String(rest)
            case "reject":
                golden.rejects.append(Reject(
                    name: String(head[1]), sender: try sender(head[2]), port: UInt16(head[3])!,
                    reason: String(head[4]), bytes: try hexBytes(rest)))
            case "record":
                golden.records[String(head[1])] = try hexBytes(rest)
            case "recordexpect":
                golden.recordExpects[String(head[1])] = String(rest)
            case "proof", "assertion", "recordmac":
                let values = try pairs(rest)
                let proof = Proof(token: values["token"] ?? values["key"] ?? [], input: values["input"]!, mac: values["mac"]!)
                switch head.first {
                case "proof": golden.proofs[String(head[1])] = proof
                case "assertion": golden.assertions[String(head[1])] = proof
                default: golden.recordMACs[String(head[1])] = proof
                }
            default:
                break
            }
        }
        for entry in pending {
            guard let expect = expects[entry.name] else { throw Missing(name: "expect " + entry.name) }
            golden.frames.append(Frame(name: entry.name, sender: entry.sender, port: entry.port, bytes: entry.bytes, expect: expect))
        }
        return golden
    }

    private static func parseFields(_ text: Substring) throws -> [Field] {
        if text == "-" { return [] }
        return try text.split(separator: " ").map { try parseField($0) }
    }

    private static func parseField(_ token: Substring) throws -> Field {
        guard let colon = token.firstIndex(of: ":") else { throw Malformed(line: String(token)) }
        let name = String(token[..<colon])
        let spec = String(token[token.index(after: colon)...])
        if spec.hasPrefix("list") {
            guard let open = spec.firstIndex(of: "(") else { throw Malformed(line: spec) }
            let head = spec[..<open].split(separator: ":")
            let item = try spec[spec.index(after: open)...].dropLast().split(separator: "|").map { try parseField($0) }
            return Field(name: name, kind: .list(
                width: head[0] == "list8" ? 1 : 2, range: try range(head[1]), item: item))
        }
        if spec.hasPrefix("b8:") || spec.hasPrefix("b16:") {
            let head = spec.split(separator: ":")
            return Field(name: name, kind: .bytes(width: head[0] == "b8" ? 1 : 2, range: try range(head[1])))
        }
        if spec.hasPrefix("fixed") {
            return Field(name: name, kind: .fixed(Int(spec.dropFirst(5))!))
        }
        var base = spec
        var allowed: Set<UInt64>?
        var minimum: UInt64?
        var maximum: UInt64?
        if let open = spec.firstIndex(of: "{") {
            base = String(spec[..<open])
            allowed = Set(spec[spec.index(after: open)...].dropLast().split(separator: ",").map { UInt64($0)! })
        } else if let range = spec.range(of: ">=") {
            base = String(spec[..<range.lowerBound])
            minimum = UInt64(spec[range.upperBound...])
        } else if let range = spec.range(of: "<=") {
            base = String(spec[..<range.lowerBound])
            maximum = UInt64(spec[range.upperBound...])
        }
        let width = ["u8": 1, "u16": 2, "u32": 4, "u64": 8][base]
        guard let width else { throw Malformed(line: spec) }
        return Field(name: name, kind: .uint(width: width, allowed: allowed, minimum: minimum, maximum: maximum))
    }

    private static func range(_ text: Substring) throws -> ClosedRange<Int> {
        let ends = text.split(separator: "-")
        guard ends.count == 2, let low = Int(ends[0]), let high = Int(ends[1]) else { throw Malformed(line: String(text)) }
        return low ... high
    }

    // MARK: The layouts' own reader

    /// What the layouts say a frame is, or the first check it fails: the same
    /// checks in the same order as the fixture's `reject` reasons.
    func read(_ bytes: [UInt8], from sender: KeyStoreSender, on port: UInt16) -> Result<String, Refusal> {
        guard bytes.count >= 16 else { return .failure(.init(reason: "size")) }
        guard Array(bytes[0 ..< 4]) == Array("KNKS".utf8) else { return .failure(.init(reason: "magic")) }
        guard bytes[4] == 1 else { return .failure(.init(reason: "version")) }
        guard bytes[6] == 0, bytes[7] == 0 else { return .failure(.init(reason: "reserved")) }
        guard let typeName = type(code: bytes[5]) else { return .failure(.init(reason: "type")) }
        let request = (8 ..< 12).reduce(UInt64(0)) { $0 | UInt64(bytes[$1]) << (8 * UInt64($1 - 8)) }
        let length = (12 ..< 16).reduce(0) { $0 | Int(bytes[$1]) << (8 * ($1 - 12)) }
        guard length <= 16384, bytes.count == 16 + length else { return .failure(.init(reason: "size")) }
        guard let route = routes.first(where: { $0.type == typeName && $0.sender == sender }) else {
            return .failure(.init(reason: "sender"))
        }
        guard route.ports.contains(port) else { return .failure(.init(reason: "port")) }
        let payload = Array(bytes[16...])
        let matching = layouts.filter { $0.type == typeName && payload.starts(with: $0.selector) }
        guard matching.count == 1 else { return .failure(.init(reason: "field")) }
        var cursor = Cursor(bytes: payload)
        guard let parts = try? Self.walk(matching[0].fields, &cursor), cursor.isAtEnd else {
            return .failure(.init(reason: "field"))
        }
        // A RESULT on 703 answers an AUTH or an ENROLL: FAILED (1), THROTTLE (3) or TEMPORARY (7), nothing else.
        if typeName == "result", port == 703, let status = Int(parts[0].split(separator: "=")[1]), ![1, 3, 7].contains(status) {
            return .failure(.init(reason: "field"))
        }
        if matching[0].fields.first?.name == "role", let role = Int(parts[0].split(separator: "=")[1]), UInt8(role) != portRoles[port] {
            return .failure(.init(reason: "role"))
        }
        return .success(([typeName + " request=\(request)"] + parts).joined(separator: " "))
    }

    /// What the record layout says a Weaver record is, or that it is refused.
    func readRecord(_ bytes: [UInt8]) -> Result<String, Refusal> {
        var cursor = Cursor(bytes: bytes)
        // The whole record is at most 4096 bytes, the limit of the frame fields that carry it.
        guard bytes.count <= 4096, let parts = try? Self.walk(recordLayout, &cursor), cursor.isAtEnd else {
            return .failure(.init(reason: "field"))
        }
        return .success((["weaver_record"] + parts).joined(separator: " "))
    }

    struct Refusal: Error, Equatable { var reason: String }

    struct Cursor {
        var bytes: [UInt8]
        var offset = 0
        var isAtEnd: Bool { offset == bytes.count }

        mutating func take(_ count: Int) throws -> ArraySlice<UInt8> {
            guard count >= 0, bytes.count - offset >= count else { throw Refusal(reason: "field") }
            defer { offset += count }
            return bytes[offset ..< offset + count]
        }

        mutating func uint(_ width: Int) throws -> UInt64 {
            try take(width).enumerated().reduce(0) { $0 | UInt64($1.element) << (8 * UInt64($1.offset)) }
        }
    }

    private static func hex(_ bytes: some Sequence<UInt8>) -> String {
        let text = bytes.map { String(format: "%02x", $0) }.joined()
        return text.isEmpty ? "-" : text
    }

    private static func walk(_ fields: [Field], _ cursor: inout Cursor) throws -> [String] {
        var parts: [String] = []
        for field in fields {
            switch field.kind {
            case .uint(let width, let allowed, let minimum, let maximum):
                let value = try cursor.uint(width)
                if let allowed, !allowed.contains(value) { throw Refusal(reason: "field") }
                if let minimum, value < minimum { throw Refusal(reason: "field") }
                if let maximum, value > maximum { throw Refusal(reason: "field") }
                parts.append("\(field.name)=\(value)")
            case .fixed(let count):
                parts.append("\(field.name)=\(hex(try cursor.take(count)))")
            case .bytes(let width, let range):
                let count = Int(try cursor.uint(width))
                guard range.contains(count) else { throw Refusal(reason: "field") }
                parts.append("\(field.name)=\(hex(try cursor.take(count)))")
            case .list(let width, let range, let item):
                let count = Int(try cursor.uint(width))
                guard range.contains(count) else { throw Refusal(reason: "field") }
                var entries: [String] = []
                for _ in 0..<count { entries.append(try walk(item, &cursor).joined(separator: ",")) }
                parts.append("\(field.name)=[\(entries.joined(separator: ";"))]")
            }
        }
        return parts
    }
}

/// A decoded frame as the layouts' field names say it, written out by hand:
/// the codec's typed values against the fixture's `expect` lines, so a field
/// that the codec reads and writes in the wrong place shows up.
enum KeyStoreSummary {
    private static func hex(_ bytes: [UInt8]) -> String {
        let text = bytes.map { String(format: "%02x", $0) }.joined()
        return text.isEmpty ? "-" : text
    }

    private static func binding(_ b: KeyStoreBinding) -> String {
        "kind=\(b.kind.rawValue),user=\(b.user),binding=\(hex(b.bindingID)),identifier=\(b.identifier)"
    }

    private static func foreign(_ f: KeyStoreForeignRecord) -> String { "slot=\(f.slot),sha=\(hex(f.sha256))" }

    private static func enrolment(_ e: KeyStoreEnrolmentRecord) -> String {
        "user=\(e.user),id=\(hex(e.enrolmentID)),epoch=\(e.epoch)"
    }

    private static func list(_ entries: [String]) -> String { "[" + entries.joined(separator: ";") + "]" }

    static func of(_ message: KeyStoreMessage) -> String {
        let head = "\(name(message.frame.type)) request=\(message.requestID)"
        let fields: [String]
        switch message.frame {
        case .bootstrap(let b):
            fields = ["boot=\(hex(b.bootID))", "km=\(hex(b.tokens.keyMint))", "wv=\(hex(b.tokens.weaver))", "fp=\(hex(b.tokens.fingerprint))"]
        case .bootstrapAck, .ack, .locked, .rekeySkip, .rekeyLost:
            fields = []
        case .nonce(let nonce):
            fields = ["nonce=\(hex(nonce))"]
        case .hello(let h):
            fields = ["role=\(h.role.rawValue)", "boot=\(hex(h.bootID))", "proof=\(hex(h.proof))"]
        case .welcome(let w):
            fields = ["tag=\(hex(w.storeTag))", "generation=\(w.generation)", "epoch=\(w.epoch)", "flags=\(w.flags)", "pin=\(hex(w.pinKeyID))"]
        case .deliver(let d):
            fields = ["tag=\(hex(d.storeTag))", "generation=\(d.generation)", "root=\(hex(d.root))", "assert=\(hex(d.assertionKey))", "flags=\(d.classCBranch ? 1 : 0)",
                      "bindings=\(list(d.bindings.map(binding)))"]
        case .ready(let ready):
            switch ready {
            case .keyMint(let epoch): fields = ["role=1", "epoch=\(epoch)"]
            case .weaver(let records, let f): fields = ["role=2", "records=\(records)", "foreign=\(list(f.map(foreign)))"]
            case .fingerprint(let e): fields = ["role=3", "enrolments=\(list(e.map(enrolment)))"]
            }
        case .epoch(let count):
            fields = ["count=\(count)"]
        case .bindings(let b):
            fields = ["bindings=\(list(b.map(binding)))"]
        case .pendingOp(let p):
            fields = ["challenge=\(p.challenge)", "ref=\(hex(p.keyRef))", "user=\(p.user)",
                      "secure=\(list(p.secureIDs.map { "id=\($0)" }))", "expiry=\(p.expiryMilliseconds)"]
        case .opEnd(let challenge):
            fields = ["challenge=\(challenge)"]
        case .open(let o):
            fields = ["sealed=\(hex(o.sealedSecret))", "kind=\(o.kind.rawValue)", "user=\(o.user)", "binding=\(hex(o.bindingID))",
                      "challenge=\(o.challenge)", "ref=\(hex(o.keyRef))"]
        case .chipMake(let c):
            fields = ["key=\(hex(c.keyID))", "face=\(c.face.rawValue)", "user=\(c.user)", "binding=\(hex(c.bindingID))"]
        case .chipSign(let c):
            fields = ["key=\(hex(c.keyID))", "digest=\(hex(c.digest))", "challenge=\(c.challenge)"]
        case .chipAgree(let c):
            fields = ["key=\(hex(c.keyID))", "peer=\(hex(c.peerPublicKey))", "challenge=\(c.challenge)"]
        case .weaverWrite(let w):
            fields = ["slot=\(w.slot)", "key=\(hex(w.key))", "value=\(hex(w.value))"]
        case .weaverRead(let r):
            fields = ["slot=\(r.slot)", "key=\(hex(r.key))", "record=\(hex(r.record))"]
        case .rekeyBegin(let pin):
            fields = ["pin=\(hex(pin))"]
        case .rekeyRecord(let record), .rekeyReplace(let record):
            fields = ["record=\(hex(record))"]
        case .rekeyDone(let outcome):
            switch outcome {
            case .done(let replaced, let skipped, let lost):
                fields = ["outcome=0", "replaced=\(replaced)", "skipped=\(skipped)", "lost=\(lost)"]
            case .aborted:
                fields = ["outcome=1"]
            }
        case .auth(let a):
            fields = ["user=\(a.user)", "enrolment=\(hex(a.enrolmentID))", "epoch=\(a.epoch)", "challenge=\(a.challenge)"]
        case .enroll(let user, let secureID):
            fields = ["user=\(user)", "secure=\(secureID)"]
        case .cancel(let request):
            fields = ["request=\(request)"]
        case .match(let m):
            fields = ["action=\(m.actionID)", "boot=\(hex(m.bootID))", "epoch=\(m.epoch)", "user=\(m.user)",
                      "enrolment=\(hex(m.enrolmentID))", "enrolment_epoch=\(m.enrolmentEpoch)",
                      "authenticator=\(m.authenticatorID)", "secure=\(m.secureID)", "challenge=\(m.challenge)",
                      "ref=\(hex(m.keyRef))", "nonce=\(hex(m.nonce))", "assertion=\(hex(m.assertion))"]
        case .enrolled(let e):
            fields = ["enrolment=\(hex(e.enrolmentID))", "epoch=\(e.epoch)", "authenticator=\(e.authenticatorID)"]
        case .invalidated(let e), .remove(let e):
            fields = ["user=\(e.user)", "enrolment=\(hex(e.enrolmentID))", "epoch=\(e.epoch)"]
        case .status(let status):
            switch status {
            case .weaverCensus(let records, let f):
                fields = ["role=2", "kind=1", "records=\(records)", "foreign=\(list(f.map(foreign)))"]
            case .authenticatorID(let user, let id):
                fields = ["role=3", "kind=2", "user=\(user)", "authenticator=\(id)"]
            }
        case .result(let r):
            fields = ["status=\(r.status.rawValue)", "timeout=\(r.timeoutMilliseconds)", "body=\(hex(r.body))"]
        }
        return ([head] + fields).joined(separator: " ")
    }

    /// A Weaver record as the fixture's `recordexpect` line says it, by hand.
    static func of(_ record: KeyStoreWeaverRecord, mac: [UInt8]) -> String {
        [
            "weaver_record", "magic=\(hex(KeyStoreWeaverRecord.magic))", "version=\(KeyStoreWeaverRecord.version)",
            "tag=\(hex(record.header.storeTag))", "generation=\(record.header.generation)", "pin=\(hex(record.header.pinKeyID))",
            "slot=\(record.header.slot)", "rounds=\(record.rounds)", "nonce=\(hex(record.nonce))", "iv=\(hex(record.iv))",
            "value=\(hex(record.sealedValue))", "escrow=\(hex(record.escrow))", "mac=\(hex(mac))",
        ].joined(separator: " ")
    }

    /// The type's name as the fixture spells it (`pendingOp` is `pending_op`).
    static func name(_ type: KeyStoreFrameType) -> String {
        var result = ""
        for character in "\(type)" {
            if character.isUppercase { result += "_" + character.lowercased() } else { result.append(character) }
        }
        return result
    }
}
