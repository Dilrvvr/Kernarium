// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
@testable import AndariumCore

/// The golden frames of the clipboard wire, which the guest's builder and the
/// host both test against (`tests/unit/andarium/fixtures`).
enum ClipboardFixture {
    struct Frame {
        var name: String
        var bytes: [UInt8]
        /// The `expect` line's fields.
        var expected: [String: String]
        var kindName: String
    }

    struct Reject {
        var name: String
        var by: String
        var reason: String
        var bytes: [UInt8]
    }

    struct KindLine {
        var name: String
        var code: Int
        var direction: String
        var flags: Set<String>
        var hasBody: Bool
    }

    struct File {
        var constants: [String: Int] = [:]
        var kinds: [KindLine] = []
        var frames: [Frame] = []
        var rejects: [Reject] = []
    }

    static func read() throws -> File {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/clipboard-golden-frames.txt")
        let text = try String(contentsOf: url, encoding: .utf8)
        var file = File()
        var frameBytes: [String: [UInt8]] = [:]
        var order: [String] = []
        var expects: [String: (String, [String: String])] = [:]
        for line in text.split(separator: "\n") where !line.hasPrefix("#") {
            let words = line.split(separator: " ", omittingEmptySubsequences: true).map(String.init)
            guard let first = words.first else { continue }
            switch first {
            case "const":
                file.constants[words[1]] = Int(words[2])!
            case "kind":
                file.kinds.append(KindLine(
                    name: words[1], code: Int(words[2])!, direction: words[3],
                    flags: Set(words[4].dropFirst("flags=".count).split(separator: ",").map(String.init).filter { $0 != "-" }),
                    hasBody: words[5] == "body=yes"))
            case "frame":
                let name = String(words[1].dropLast())
                frameBytes[name] = words[2...].map { UInt8($0, radix: 16)! }
                order.append(name)
            case "expect":
                let name = String(words[1].dropLast())
                var fields: [String: String] = [:]
                for pair in words[3...] {
                    let parts = pair.split(separator: "=", maxSplits: 1, omittingEmptySubsequences: false)
                    fields[String(parts[0])] = String(parts[1])
                }
                expects[name] = (words[2], fields)
            case "reject":
                let name = words[1]
                let by = String(words[2].dropFirst("by=".count))
                let reason = String(words[3].dropFirst("reason=".count).dropLast())
                let bytes = words[4...].map { UInt8($0, radix: 16)! }
                file.rejects.append(Reject(name: name, by: by, reason: reason, bytes: bytes))
            default:
                continue
            }
        }
        for name in order {
            let (kind, fields) = expects[name]!
            file.frames.append(Frame(name: name, bytes: frameBytes[name]!, expected: fields, kindName: kind))
        }
        return file
    }

    static func bytes(_ name: String) throws -> [UInt8] {
        guard let frame = try read().frames.first(where: { $0.name == name }) else { throw Missing(name: name) }
        return frame.bytes
    }

    struct Missing: Error { var name: String }

    static func hex(_ text: String) -> [UInt8] {
        stride(from: 0, to: text.count, by: 2).map { offset in
            let start = text.index(text.startIndex, offsetBy: offset)
            return UInt8(text[start..<text.index(start, offsetBy: 2)], radix: 16)!
        }
    }
}

extension ClipboardProtocol.Failure {
    /// The reason a `reject` line of the fixture gives.
    var fixtureName: String {
        switch self {
        case .length: "length"
        case .version: "version"
        case .kind: "kind"
        case .flags: "flags"
        case .reserved: "reserved"
        case .elig: "elig"
        case .clip: "clip"
        case .reason: "reason"
        case .identity: "identity"
        case .body: "body"
        case .utf8: "utf8"
        case .htmlWithoutText: "html-without-text"
        case .cap: "cap"
        }
    }
}
