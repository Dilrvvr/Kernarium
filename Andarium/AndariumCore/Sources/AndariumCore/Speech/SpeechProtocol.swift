// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public enum SpeechProtocol {
    public static let port: UInt32 = 5564
    public static let headerSize = 24
    public static let maximumFrameSize = 16_384
    public static let maximumPCM = 8192
    public static let maximumWindow = 32_768
    public static let sampleRate = 22_050
    public static let maximumTextBytes = 4096
    public static let maximumTextUnits = 300
    public static let maximumTagBytes = 12
    public static let maximumPrewarmTags = 8
    public static let maximumVoiceTags = 255
    public static let frameDeadline: TimeInterval = 2

    public enum Direction: Sendable { case toHost, toGuest }
    public enum Failure: String, Error {
        case length, magic, version, direction, flags, generation, id, body, phase
        case window, count, tag, value, format, state, reason, detail, range, outcome
    }

    public enum StartClass: UInt8, Sendable {
        case warm = 0, cold, afterStop, coldAfterStop
    }

    public enum Refusal: UInt8, Sendable {
        case noVoice = 1, busy, limit, bounds, unavailable
    }

    public enum Unavailable: UInt8, Sendable {
        case memory = 1, recording, version
    }

    public enum Outcome: UInt8, Sendable {
        case complete = 0, stopped, truncated, failed
    }

    /// Structural decoding distinguishes a damaged frame from a SPEAK whose
    /// lengths agree but whose field values must be checked on admission.
    public struct Speak: Equatable, Sendable {
        public let rate: UInt16
        public let pitch: UInt16
        public let tagBytes: Data
        public let textBytes: Data

        public init(rate: UInt16, pitch: UInt16, tag: String, text: String) {
            self.init(rate: rate, pitch: pitch, tagBytes: Data(tag.utf8), textBytes: Data(text.utf8))
        }

        fileprivate init(rate: UInt16, pitch: UInt16, tagBytes: Data, textBytes: Data) {
            self.rate = rate
            self.pitch = pitch
            self.tagBytes = tagBytes
            self.textBytes = textBytes
        }

        public var fields: (tag: String, text: String)? {
            guard (10...600).contains(rate), (25...400).contains(pitch),
                  let tag = SpeechProtocol.tag(tagBytes),
                  (1...maximumTextBytes).contains(textBytes.count),
                  let text = String(data: textBytes, encoding: .utf8), text.utf16.count <= maximumTextUnits
            else { return nil }
            return (tag, text)
        }
    }

    public enum Body: Equatable, Sendable {
        case helloGuest(major: UInt16, minor: UInt16, window: UInt32)
        case foreignGuest(major: UInt16, minor: UInt16, rest: Data)
        case speak(Speak)
        case stop
        case credit(UInt64)
        case prewarm([String])
        case reader(Bool)
        case helloHost(major: UInt16, minor: UInt16)
        case foreignHost(major: UInt16, minor: UInt16, rest: Data)
        case voices([String])
        case availability(Unavailable?)
        case accepted(StartClass)
        case refused(Refusal)
        case pcm(Data)
        case range(start: UInt32, end: UInt32, sample: UInt32)
        case done(Outcome, sentSamples: UInt32)
        case unknown(kind: UInt8, body: Data)
    }

    public struct Frame: Equatable, Sendable {
        public let generation: UInt32
        public let request: UInt32
        public let chunk: UInt32
        public let body: Body

        public init(generation: UInt32, request: UInt32 = 0, chunk: UInt32 = 0, body: Body) {
            self.generation = generation
            self.request = request
            self.chunk = chunk
            self.body = body
        }

        /// Serializes a typed frame. Debug builds check the result against the decoder.
        public func encoded(direction: Direction) throws -> Data {
            var payload = Data()
            let kind: UInt8
            switch body {
            case let .helloGuest(major, minor, window):
                kind = 0x01
                payload.put(major)
                payload.put(minor)
                payload.put(window)
            case let .foreignGuest(major, minor, rest), let .foreignHost(major, minor, rest):
                if case .foreignGuest = body { kind = 0x01 } else { kind = 0x81 }
                guard rest.count <= maximumFrameSize - headerSize - 4 else { throw Failure.length }
                payload.put(major)
                payload.put(minor)
                payload.append(rest)
            case .speak(let speak):
                kind = 0x02
                guard let tagLength = UInt8(exactly: speak.tagBytes.count),
                      let textLength = UInt16(exactly: speak.textBytes.count),
                      speak.tagBytes.count + speak.textBytes.count <= maximumFrameSize - headerSize - 7
                else { throw Failure.length }
                payload.put(speak.rate)
                payload.put(speak.pitch)
                payload.append(tagLength)
                payload.append(speak.tagBytes)
                payload.put(textLength)
                payload.append(speak.textBytes)
            case .stop: kind = 0x03
            case .credit(let consumed):
                kind = 0x04
                payload.put(consumed)
            case .prewarm(let tags):
                kind = 0x05
                payload = try encodeTags(tags, limit: maximumPrewarmTags)
            case .reader(let on):
                kind = 0x06
                payload.append(on ? 1 : 0)
            case let .helloHost(major, minor):
                kind = 0x81
                payload.put(major)
                payload.put(minor)
                payload.put(UInt32(sampleRate))
                payload.append(contentsOf: [1, 1, 0, 0])
            case .voices(let tags):
                kind = 0x82
                payload = try encodeTags(tags, limit: maximumVoiceTags)
            case .availability(let reason):
                kind = 0x83
                payload.append(contentsOf: [reason == nil ? 1 : 0, reason?.rawValue ?? 0])
            case .accepted(let start):
                kind = 0x84
                payload.append(contentsOf: [0, start.rawValue])
            case .refused(let reason):
                kind = 0x84
                payload.append(contentsOf: [1, reason.rawValue])
            case .pcm(let bytes):
                kind = 0x85
                payload = bytes
            case let .range(start, end, sample):
                kind = 0x86
                payload.put(start)
                payload.put(end)
                payload.put(sample)
            case let .done(outcome, sentSamples):
                kind = 0x87
                payload.append(outcome.rawValue)
                payload.put(sentSamples)
            case let .unknown(code, bytes):
                kind = code
                payload = bytes
            }

            guard payload.count <= maximumFrameSize - headerSize else { throw Failure.length }
            var bytes = Data()
            bytes.put(UInt32(headerSize - 4 + payload.count))
            bytes.append(contentsOf: [0x4b, 0x53, 0x50, 0x48, 1, kind, 0, 0])
            bytes.put(generation)
            bytes.put(request)
            bytes.put(chunk)
            bytes.append(payload)
            #if DEBUG
            guard try decode(bytes, direction: direction) == self else { throw Failure.body }
            #endif
            return bytes
        }
    }

    /// The first four bytes bound allocation before a complete frame arrives.
    public static func frameSize(_ prefix: Data) throws -> Int {
        var cursor = Cursor(prefix)
        let size = Int(try cursor.take(UInt32.self)) + 4
        guard (headerSize...maximumFrameSize).contains(size) else { throw Failure.length }
        return size
    }

    public static func decode(
        _ data: Data, direction: Direction, expectHello: Bool = false, generation expected: UInt32? = nil
    ) throws -> Frame {
        guard data.count >= headerSize, try frameSize(data) == data.count else { throw Failure.length }
        var cursor = Cursor(data)
        _ = try cursor.take(UInt32.self)
        guard try cursor.bytes(4) == Data([0x4b, 0x53, 0x50, 0x48]) else { throw Failure.magic }
        guard try cursor.byte() == 1 else { throw Failure.version }
        let kind = try cursor.byte()
        guard try cursor.take(UInt16.self) == 0 else { throw Failure.flags }
        switch direction {
        case .toHost: guard (0x01...0x7f).contains(kind) else { throw Failure.direction }
        case .toGuest: guard (0x81...0xff).contains(kind) else { throw Failure.direction }
        }
        let generation = try cursor.take(UInt32.self)
        let request = try cursor.take(UInt32.self)
        let chunk = try cursor.take(UInt32.self)
        let hello = kind == 0x01 || kind == 0x81
        if expectHello, !hello { throw Failure.phase }
        if let expected {
            guard generation == expected else { throw Failure.generation }
            guard !hello else { throw Failure.phase }
        } else if !hello, generation == 0 {
            throw Failure.generation
        }
        let body = try decodeBody(kind, cursor: &cursor)
        guard cursor.remaining == 0 else { throw Failure.body }
        if hello, (kind == 0x01) != (generation == 0) { throw Failure.generation }
        switch kind {
        case 0x03: guard request != 0 else { throw Failure.id }
        case 0x02, 0x84...0x87: guard request != 0, chunk != 0 else { throw Failure.id }
        case 0x01, 0x04...0x06, 0x81...0x83:
            guard request == 0, chunk == 0 else { throw Failure.id }
        default: break
        }
        return Frame(generation: generation, request: request, chunk: chunk, body: body)
    }

    private static func decodeBody(_ kind: UInt8, cursor: inout Cursor) throws -> Body {
        switch kind {
        case 0x01:
            let major = try cursor.take(UInt16.self)
            let minor = try cursor.take(UInt16.self)
            if major != 1 { return .foreignGuest(major: major, minor: minor, rest: try cursor.bytes(cursor.remaining)) }
            guard cursor.remaining == 4 else { throw Failure.body }
            let window = try cursor.take(UInt32.self)
            guard (UInt32(maximumPCM)...UInt32(maximumWindow)).contains(window), window.isMultiple(of: 2)
            else { throw Failure.window }
            return .helloGuest(major: major, minor: minor, window: window)
        case 0x02:
            let rate = try cursor.take(UInt16.self)
            let pitch = try cursor.take(UInt16.self)
            let tag = try cursor.bytes(Int(cursor.byte()))
            let text = try cursor.bytes(Int(cursor.take(UInt16.self)))
            return .speak(Speak(rate: rate, pitch: pitch, tagBytes: tag, textBytes: text))
        case 0x03: return .stop
        case 0x04:
            let value = try cursor.take(UInt64.self)
            guard value.isMultiple(of: 2) else { throw Failure.value }
            return .credit(value)
        case 0x05: return .prewarm(try tags(&cursor, count: 1...maximumPrewarmTags))
        case 0x06:
            let value = try cursor.byte()
            guard value <= 1 else { throw Failure.value }
            return .reader(value == 1)
        case 0x81:
            let major = try cursor.take(UInt16.self)
            let minor = try cursor.take(UInt16.self)
            if major != 1 { return .foreignHost(major: major, minor: minor, rest: try cursor.bytes(cursor.remaining)) }
            guard cursor.remaining == 8 else { throw Failure.body }
            guard try cursor.take(UInt32.self) == sampleRate,
                  try cursor.byte() == 1, try cursor.byte() == 1, try cursor.take(UInt16.self) == 0
            else { throw Failure.format }
            return .helloHost(major: major, minor: minor)
        case 0x82:
            let tags = try tags(&cursor, count: 0...maximumVoiceTags)
            guard tags == tags.sorted(), Set(tags.map { $0.lowercased() }).count == tags.count
            else { throw Failure.tag }
            return .voices(tags)
        case 0x83:
            let state = try cursor.byte()
            let reason = try cursor.byte()
            guard state <= 1 else { throw Failure.state }
            if state == 1, reason == 0 { return .availability(nil) }
            guard state == 0, let off = Unavailable(rawValue: reason) else { throw Failure.reason }
            return .availability(off)
        case 0x84:
            let result = try cursor.byte()
            let detail = try cursor.byte()
            if result == 0, let start = StartClass(rawValue: detail) { return .accepted(start) }
            if result == 1, let reason = Refusal(rawValue: detail) { return .refused(reason) }
            throw Failure.detail
        case 0x85:
            let count = cursor.remaining
            guard (2...maximumPCM).contains(count), count.isMultiple(of: 2) else { throw Failure.body }
            return .pcm(try cursor.bytes(count))
        case 0x86:
            let start = try cursor.take(UInt32.self)
            let end = try cursor.take(UInt32.self)
            let sample = try cursor.take(UInt32.self)
            guard start < end else { throw Failure.range }
            return .range(start: start, end: end, sample: sample)
        case 0x87:
            guard let outcome = try Outcome(rawValue: cursor.byte()) else { throw Failure.outcome }
            return .done(outcome, sentSamples: try cursor.take(UInt32.self))
        default: return .unknown(kind: kind, body: try cursor.bytes(cursor.remaining))
        }
    }

    private static func tags(_ cursor: inout Cursor, count: ClosedRange<Int>) throws -> [String] {
        let size = Int(try cursor.byte())
        guard count.contains(size) else { throw Failure.count }
        return try (0..<size).map { _ in
            let length = Int(try cursor.byte())
            guard let tag = tag(try cursor.bytes(length)) else { throw Failure.tag }
            return tag
        }
    }

    private static func encodeTags(_ tags: [String], limit: Int) throws -> Data {
        guard tags.count <= limit else { throw Failure.count }
        var data = Data([UInt8(tags.count)])
        for value in tags {
            let bytes = Data(value.utf8)
            guard tag(bytes) != nil else { throw Failure.tag }
            data.append(UInt8(bytes.count))
            data.append(bytes)
        }
        return data
    }

    private static func tag(_ bytes: Data) -> String? {
        guard (2...maximumTagBytes).contains(bytes.count),
              let tag = String(data: bytes, encoding: .ascii), reducedTag(tag) == tag else { return nil }
        return tag
    }

    public static func reducedTag(_ input: String) -> String? {
        let parts = input.replacingOccurrences(of: "_", with: "-").split(separator: "-", omittingEmptySubsequences: false)
        guard let language = parts.first, (2...3).contains(language.utf8.count), letters(language) else { return nil }
        var count = 1
        if count < parts.count, parts[count].utf8.count == 4, letters(parts[count]) { count += 1 }
        if count < parts.count {
            let part = parts[count]
            let region = (part.utf8.count == 2 && letters(part))
                || (part.utf8.count == 3 && part.utf8.allSatisfy { (48...57).contains($0) })
            if region { count += 1 }
        }
        return parts.prefix(count).joined(separator: "-")
    }

    private static func letters(_ part: Substring) -> Bool {
        part.utf8.allSatisfy { (65...90).contains($0) || (97...122).contains($0) }
    }

    private struct Cursor {
        let data: Data
        var offset: Data.Index

        init(_ data: Data) {
            self.data = data
            offset = data.startIndex
        }

        var remaining: Int { data.endIndex - offset }

        mutating func byte() throws -> UInt8 {
            guard remaining > 0 else { throw Failure.body }
            defer { offset += 1 }
            return data[offset]
        }

        mutating func bytes(_ count: Int) throws -> Data {
            guard remaining >= count else { throw Failure.body }
            defer { offset += count }
            return data.subdata(in: offset..<(offset + count))
        }

        mutating func take<T: FixedWidthInteger>(_ type: T.Type) throws -> T {
            let count = MemoryLayout<T>.size
            guard remaining >= count else { throw Failure.body }
            defer { offset += count }
            return data.withUnsafeBytes {
                T(littleEndian: $0.loadUnaligned(fromByteOffset: offset - data.startIndex, as: T.self))
            }
        }
    }
}

private extension Data {
    mutating func put<T: FixedWidthInteger>(_ value: T) {
        var littleEndian = value.littleEndian
        Swift.withUnsafeBytes(of: &littleEndian) { append(contentsOf: $0) }
    }
}
