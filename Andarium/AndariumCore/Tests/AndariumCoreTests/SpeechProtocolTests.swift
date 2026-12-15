// SPDX-License-Identifier: GPL-2.0-or-later
// Speech framing against the byte fixtures shared with the guest.

import Foundation
import Testing
import AndariumCore

struct SpeechProtocolTests {
    typealias Wire = SpeechProtocol

    @Test func goldenFrames() throws {
        let document = try fixture()
        var bytesByName: [Substring: Data] = [:]
        var checked: Set<Substring> = []
        for line in document.split(separator: "\n") {
            if line.hasPrefix("frame ") {
                let words = line.split(separator: " ", maxSplits: 2)
                let name = try #require(words.dropFirst().first).dropLast()
                let hex = try #require(words.last)
                bytesByName[name] = try unhex(hex)
            } else if line.hasPrefix("expect ") {
                let words = line.split(separator: " ", maxSplits: 2)
                let name = try #require(words.dropFirst().first).dropLast()
                let bytes = try #require(bytesByName[name])
                let direction: Wire.Direction = bytes[9] < 0x80 ? .toHost : .toGuest
                let frame = try Wire.decode(bytes, direction: direction)
                let expected = try #require(words.last)
                #expect(fields(frame) == expected, "fixture \(name)")
                if expected != "skip" {
                    #expect(try frame.encoded(direction: direction) == bytes, "fixture \(name)")
                }
                checked.insert(name)
            }
        }
        #expect(checked.count == 84)
        #expect(checked == Set(bytesByName.keys))
    }

    @Test func goldenRejects() throws {
        for line in try fixture().split(separator: "\n") {
            let fields = line.split(separator: " ")
            guard fields.first == "reject" else { continue }
            let name = try #require(fields.dropFirst().first)
            let hex = try #require(fields.last)
            let bytes = try unhex(hex)
            let direction: Wire.Direction = fields.contains("by=host") ? .toHost : .toGuest
            let reason = try #require(fields.first { $0.hasPrefix("reason=") })
            if reason == "reason=deadline:" {
                #expect(try Wire.frameSize(bytes) > bytes.count, "fixture \(name)")
                #expect(Wire.frameDeadline == 2)
                continue
            }
            let failure = try #require(Wire.Failure(rawValue: String(reason.dropFirst(7).dropLast())))
            #expect(throws: failure, "fixture \(name)") { try Wire.decode(bytes, direction: direction) }
        }
    }

    func fixture() throws -> String {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/speech-golden-frames.txt")
        return try String(contentsOf: url, encoding: .utf8)
    }

    #if DEBUG
    @Test func invalidHostFramesCannotBeEncoded() {
        let duplicate = Wire.Frame(generation: 1, body: .voices(["en-US", "en-us"]))
        let unsorted = Wire.Frame(generation: 1, body: .voices(["zh-CN", "en-US"]))
        let wrongDirection = Wire.Frame(generation: 1, request: 1, chunk: 1, body: .stop)
        let noGeneration = Wire.Frame(generation: 0, body: .helloHost(major: 1, minor: 0))
        let noChunk = Wire.Frame(generation: 1, request: 1, body: .accepted(.warm))
        let wrongFormat = Wire.Frame(generation: 1, body: .unknown(kind: 0x81, body: Data(repeating: 0, count: 12)))
        let invalidRange = Wire.Frame(generation: 1, request: 1, chunk: 1, body: .range(start: 2, end: 2, sample: 0))
        for frame in [duplicate, unsorted, wrongDirection, noGeneration, noChunk, wrongFormat, invalidRange] {
            #expect(throws: Wire.Failure.self) { try frame.encoded(direction: .toGuest) }
        }
        for size in [0, 1, 8193, 8194, Wire.maximumFrameSize] {
            let frame = Wire.Frame(generation: 1, request: 1, chunk: 1, body: .pcm(Data(count: size)))
            #expect(throws: Wire.Failure.self) { try frame.encoded(direction: .toGuest) }
        }
    }

    #endif

    func unhex(_ hex: Substring) throws -> Data {
        let values = Array(hex.utf8)
        try #require(values.count.isMultiple(of: 2))
        return try Data(stride(from: 0, to: values.count, by: 2).map { index in
            try #require(UInt8(String(decoding: values[index..<(index + 2)], as: UTF8.self), radix: 16))
        })
    }

    @Test func goldenStreams() throws {
        let rows = try fixture().split(separator: "\n")
        var actual: [Substring: [String]] = [:]
        for row in rows where row.hasPrefix("stream ") {
            let parts = row.split(separator: " ", maxSplits: 3)
            let data = try unhex(parts[3])
            var rest = data
            var descriptions: [String] = []
            while !rest.isEmpty {
                let size = try Wire.frameSize(rest)
                try #require(rest.count >= size)
                let direction: Wire.Direction = parts[2] == "by=host:" ? .toHost : .toGuest
                descriptions.append(fields(try Wire.decode(rest.prefix(size), direction: direction)))
                rest = rest.dropFirst(size)
            }
            actual[parts[1]] = descriptions
        }
        for row in rows where row.hasPrefix("expect-stream ") {
            let parts = row.split(separator: " ", maxSplits: 2)
            let expected = parts[2].components(separatedBy: " | ")
            #expect(actual.removeValue(forKey: parts[1].dropLast()) == expected)
        }
        #expect(actual.isEmpty)
    }

    private func hex(_ bytes: Data) -> String { bytes.map { String(format: "%02x", $0) }.joined() }

    private func fields(_ frame: Wire.Frame) -> String {
        let ids = "generation=\(frame.generation) request=\(frame.request) chunk=\(frame.chunk)"
        func tags(_ values: [String]) -> String { values.isEmpty ? "-" : values.joined(separator: ",") }
        switch frame.body {
        case let .helloGuest(major, minor, window):
            return "HELLO_G \(ids) major=\(major) minor=\(minor) window=\(window)"
        case let .foreignGuest(major, minor, rest):
            return "HELLO_G \(ids) major=\(major) minor=\(minor) rest=\(hex(rest))"
        case .speak(let speak):
            let tag = String(decoding: speak.tagBytes, as: UTF8.self)
            return "SPEAK \(ids) rate=\(speak.rate) pitch=\(speak.pitch) tag=\(tag) text=\(hex(speak.textBytes))"
        case .stop: return "STOP \(ids)"
        case .credit(let consumed): return "CREDIT \(ids) consumed=\(consumed)"
        case .prewarm(let values): return "PREWARM \(ids) tags=\(tags(values))"
        case .reader(let on): return "READER \(ids) on=\(on ? 1 : 0)"
        case let .helloHost(major, minor):
            return "HELLO_H \(ids) major=\(major) minor=\(minor) sample-rate=\(Wire.sampleRate) channels=1 encoding=1"
        case let .foreignHost(major, minor, rest):
            return "HELLO_H \(ids) major=\(major) minor=\(minor) rest=\(hex(rest))"
        case .voices(let values): return "VOICES \(ids) tags=\(tags(values))"
        case .availability(let reason):
            let name = reason.map { ["memory", "recording", "version"][Int($0.rawValue) - 1] } ?? "none"
            return "AVAIL \(ids) state=\(reason == nil ? "on" : "off") reason=\(name)"
        case .accepted(let start):
            let name = ["warm", "cold", "after-stop", "cold-after-stop"][Int(start.rawValue)]
            return "ACK \(ids) result=accepted class=\(name)"
        case .refused(let reason):
            let name = ["novoice", "busy", "limit", "bounds", "unavailable"][Int(reason.rawValue) - 1]
            return "ACK \(ids) result=refused reason=\(name)"
        case .pcm(let bytes): return "PCM \(ids) samples=\(hex(bytes))"
        case let .range(start, end, sample):
            return "RANGE \(ids) text-start=\(start) text-end=\(end) start-sample=\(sample)"
        case let .done(outcome, count):
            let name = ["complete", "stopped", "truncated", "failed"][Int(outcome.rawValue)]
            return "DONE \(ids) outcome=\(name) sent-samples=\(count)"
        case .unknown: return "skip"
        }
    }
}
