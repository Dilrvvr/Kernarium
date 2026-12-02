// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing

@testable import AndariumCore

/// The host's side of the media bridge wire against the golden frames in
/// `tests/unit/andarium/fixtures/media-bridge-golden-frames.txt`, which the
/// tool's own test reads too, and against every bound of that file's header.
/// The guest is hostile: each bound is asserted from both sides, the last
/// value inside it and the first outside it.
struct MediaBridgeProtocolTests {
    private static let hello = MediaBridgeGuestFrames.hello()

    /// Decodes `chunks` on a fresh decoder that has taken HELLO, at one time.
    private func decode(
        _ chunks: [Data], hello: Bool = true, at now: Double = 0
    ) throws -> (events: [MediaBridgeEvent], decoder: MediaBridgeDecoder) {
        var decoder = MediaBridgeDecoder()
        var events: [MediaBridgeEvent] = []
        if hello { events += try decoder.feed(Self.hello, at: now) }
        for chunk in chunks { events += try decoder.feed(chunk, at: now) }
        return (events, decoder)
    }

    private func violation(_ chunks: [Data], hello: Bool = true, at now: Double = 0) -> MediaBridgeViolation? {
        do {
            _ = try decode(chunks, hello: hello, at: now)
            return nil
        } catch let violation as MediaBridgeViolation {
            return violation
        } catch {
            return nil
        }
    }

    private func now(_ edit: (inout MediaBridgeNowWire) -> Void) -> Data {
        var wire = MediaBridgeNowWire()
        edit(&wire)
        return wire.frame()
    }

    // MARK: The golden vectors

    @Test func theToolsFramesDecodeToExactlyTheirFields() throws {
        var checked = Set<String>()
        for vector in try MediaBridgeGolden.vectors() {
            let event: MediaBridgeEvent
            switch vector.kind {
            case "hello": event = .hello(vector.hello())
            case "now": event = .now(vector.now())
            case "artwork": event = .artwork(vector.artwork())
            case "result": event = .result(vector.result())
            default: continue
            }
            let needsHello = vector.kind != "hello"
            // As one chunk, a byte at a time, and in seeded random pieces.
            var pieces: [[Data]] = [[vector.bytes], vector.bytes.map { Data([$0]) }]
            var generator = SeededGenerator(seed: 11)
            for _ in 0..<8 {
                var rest = vector.bytes[...]
                var chunks: [Data] = []
                while !rest.isEmpty {
                    let take = min(Int.random(in: 1...40, using: &generator), rest.count)
                    chunks.append(Data(rest.prefix(take)))
                    rest = rest.dropFirst(take)
                }
                pieces.append(chunks)
            }
            for chunks in pieces {
                let result = try decode(chunks, hello: needsHello)
                let wanted = needsHello ? [MediaBridgeEvent.hello(MediaBridgeHello(version: 1, artworkSide: 512, flags: 0)), event] : [event]
                #expect(result.events == wanted, "\(vector.name)")
                #expect(!result.decoder.isMidFrame, "\(vector.name)")
                #expect(result.decoder.bufferedBytes == 0, "\(vector.name)")
            }
            checked.insert(vector.name)
        }
        // Every kind the host reads is in the fixture.
        #expect(checked.count == 16, "\(checked.sorted())")
    }

    @Test func theGuestEncoderOfTheTestsMakesTheGoldenBytes() throws {
        // The fuzz below builds its frames with the encoder, so it must make the
        // tool's bytes.
        for vector in try MediaBridgeGolden.vectors() {
            switch vector.kind {
            case "hello":
                #expect(MediaBridgeGuestFrames.hello() == vector.bytes)
            case "now":
                #expect(MediaBridgeGuestFrames.now(vector.now()) == vector.bytes, "\(vector.name)")
            case "result":
                let result = vector.result()
                #expect(MediaBridgeGuestFrames.result(id: result.commandID, status: result.status.rawValue) == vector.bytes)
            case "artwork":
                let art = vector.artwork()
                var wire = MediaBridgeGuestFrames.artwork(id: art.id, width: UInt16(art.width), height: UInt16(art.height))
                wire.replaceSubrange(16..., with: art.rgba)
                #expect(wire == vector.bytes, "\(vector.name)")
            default:
                break
            }
        }
    }

    @Test func theHostWritesExactlyTheGoldenCommandBytes() throws {
        var count = 0
        for vector in try MediaBridgeGolden.vectors() where vector.kind == "command" {
            let command = vector.command()
            #expect(MediaBridgeEncoder.frame(for: command) == vector.bytes, "\(vector.name)")
            count += 1
        }
        #expect(count == 12)
    }

    @Test func theOpsThatHostAsksForBecomeTheToolsOps() {
        let package = "org.example.player"
        func command(_ op: AndroidMediaOp) -> MediaBridgeCommand { MediaBridgeCommand(id: 5, asking: op, of: package) }
        #expect(command(.play).op == 1)
        #expect(command(.pause).op == 2)
        #expect(command(.next).op == 4)
        #expect(command(.previous).op == 5)
        #expect(command(.fastForward).op == 7)
        #expect(command(.rewind).op == 8)
        #expect(command(.stop).op == 9)
        #expect(command(.seek(positionMs: 95_000)).op == 6)
        #expect(command(.seek(positionMs: 95_000)).argument == 95_000)
        // A seek stays inside the range the tool accepts, whatever iOS asked.
        #expect(command(.seek(positionMs: -5)).argument == 0)
        #expect(command(.seek(positionMs: Int64.max)).argument == MediaBridgeProtocol.maxMs)
        // The argument is read for a seek only.
        #expect(command(.next).argument == 0)
    }

    @Test func aCommandWhosePackageIsTooLongIsNotWritten() {
        let long = String(repeating: "a", count: 256)
        #expect(MediaBridgeEncoder.frame(for: MediaBridgeCommand(id: 1, op: 1, package: long)) == nil)
        let edge = String(repeating: "a", count: 255)
        #expect(MediaBridgeEncoder.frame(for: MediaBridgeCommand(id: 1, op: 1, package: edge)) != nil)
    }

    @Test func theLargestPictureStartsWithTheGoldenPrefixAndIsTaken() throws {
        let vector = try MediaBridgeGolden.vector("prefix-artwork-max")
        let total = Int(vector.fields["total"] ?? "0") ?? 0
        #expect(total == 1_048_592)
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        // The prefix alone is within the bounds: the pixels are owed.
        #expect(try decoder.feed(vector.bytes, at: 0).isEmpty)
        #expect(decoder.isMidFrame)
        let pixels = Data(repeating: 0xAB, count: total - vector.bytes.count)
        let events = try decoder.feed(pixels, at: 0)
        guard case .artwork(let art)? = events.first else {
            Issue.record("no picture: \(events)")
            return
        }
        #expect(art.id == 0xFFFF_FFFF && art.width == 512 && art.height == 512)
        #expect(art.rgba.count == 512 * 512 * 4)
    }

    // MARK: Frames the host skips

    @Test func aFrameOfAnUnknownTypeWithinTheBoundIsSkipped() throws {
        let skip = try MediaBridgeGolden.vector("skip-unknown-type").bytes
        let result = try decode([skip, MediaBridgeGuestFrames.result(id: 1, status: 0)])
        #expect(result.events.contains(.skipped(type: 0x7E)))
        #expect(result.events.last == .result(MediaBridgeResult(commandID: 1, status: .sent)))
        // A frame of the other direction is not one of the guest's either.
        let command = try MediaBridgeGolden.vector("command-play").bytes
        #expect(try decode([command]).events.last == .skipped(type: 0x81))
        // An empty one too.
        let empty = MediaBridgeGuestFrames.frame(type: 0x55, payload: Data())
        let after = try decode([empty, MediaBridgeGuestFrames.result(id: 2, status: 1)])
        #expect(after.events.last == .result(MediaBridgeResult(commandID: 2, status: .noSuchSession)))
    }

    @Test func aSkippedFrameIsNeverHeld() throws {
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        let frame = MediaBridgeGuestFrames.frame(type: 0x66, payload: Data(repeating: 1, count: 16_384))
        for offset in stride(from: 0, to: frame.count, by: 997) {
            _ = try decoder.feed(frame[offset..<min(offset + 997, frame.count)], at: 0)
            #expect(decoder.bufferedBytes == 0)
        }
        #expect(!decoder.isMidFrame)
    }

    // MARK: Every frame the tool never writes

    private static let refusals: [String: MediaBridgeViolation] = [
        "refuse-host-magic": .badMagic,
        "refuse-host-reserved": .badReserved,
        "refuse-host-oversize": .payloadTooLarge(type: 2, length: 16_385),
        "refuse-host-artwork-oversize": .payloadTooLarge(type: 3, length: 1_048_585),
        "refuse-host-now-trailing": .layout(type: 2),
        "refuse-host-now-truncated": .layout(type: 2),
        "refuse-host-now-present-2": .field(.present),
        "refuse-host-now-absent-trailing": .layout(type: 2),
        "refuse-host-now-state-12": .field(.state),
        "refuse-host-now-type-3": .field(.playbackType),
        "refuse-host-now-package": .package,
        "refuse-host-now-package-256": .package,
        "refuse-host-now-string-1025": .text(.tooLong),
        "refuse-host-now-utf8": .text(.invalidUTF8),
        "refuse-host-now-utf8-surrogate": .text(.invalidUTF8),
        "refuse-host-now-utf8-overlong": .text(.invalidUTF8),
        "refuse-host-now-position": .field(.position),
        "refuse-host-now-position-large": .field(.position),
        "refuse-host-now-duration-zero": .field(.duration),
        "refuse-host-now-speed-nan": .field(.speed),
        "refuse-host-now-speed-17": .field(.speed),
        "refuse-host-artwork-length": .artwork(.length),
        "refuse-host-artwork-length-long": .artwork(.length),
        "refuse-host-artwork-side-513": .artwork(.side),
        "refuse-host-artwork-zero-width": .artwork(.side),
        "refuse-host-artwork-zero-height": .artwork(.side),
        "refuse-host-artwork-id-0": .artwork(.id),
        "refuse-host-artwork-short": .layout(type: 3),
        "refuse-host-hello-version": .helloVersion(2),
        "refuse-host-hello-short": .layout(type: 1),
        "refuse-host-result-short": .layout(type: 4),
        "refuse-host-result-status-4": .field(.resultStatus),
    ]

    @Test func everyFrameTheToolNeverWritesEndsTheStream() throws {
        var seen = Set<String>()
        for vector in try MediaBridgeGolden.vectors() where vector.name.hasPrefix("refuse-host-") {
            let expected = try #require(Self.refusals[vector.name], "no expectation for \(vector.name)")
            let isHello = vector.name.hasPrefix("refuse-host-hello")
            // Whole, a byte at a time and in halves: the same reason each time.
            let halves = [Data(vector.bytes.prefix(vector.bytes.count / 2)), Data(vector.bytes.dropFirst(vector.bytes.count / 2))]
            for chunks in [[vector.bytes], vector.bytes.map { Data([$0]) }, halves] {
                var decoder = MediaBridgeDecoder()
                if !isHello { _ = try decoder.feed(Self.hello, at: 0) }
                var thrown: MediaBridgeViolation?
                for chunk in chunks where thrown == nil {
                    do { _ = try decoder.feed(chunk, at: 0) } catch let error as MediaBridgeViolation { thrown = error }
                }
                #expect(thrown == expected, "\(vector.name): \(String(describing: thrown))")
                // A closed stream holds nothing and reads nothing more.
                #expect(decoder.bufferedBytes == 0 && !decoder.isMidFrame, "\(vector.name)")
                #expect(throws: MediaBridgeViolation.self) { _ = try decoder.feed(Self.hello, at: 0) }
            }
            seen.insert(vector.name)
        }
        #expect(seen == Set(Self.refusals.keys), "a vector of the fixture has no expectation, or the other way round")
    }

    @Test func theHeaderOfAnOversizeFrameEndsTheStreamBeforeAnyPayloadIsRead() throws {
        for (type, length) in [(UInt8(0x02), UInt32(16_385)), (0x01, 16_385), (0x04, 99_999), (0x7E, 16_385),
                                (0x81, 0xFFFF_FFFF), (0x03, 1_048_585), (0x03, 0xFFFF_FFFF)] {
            var decoder = MediaBridgeDecoder()
            _ = try decoder.feed(Self.hello, at: 0)
            let header = MediaBridgeGuestFrames.frame(type: type, payload: Data(), length: length)
            #expect(throws: MediaBridgeViolation.payloadTooLarge(type: type, length: length)) {
                _ = try decoder.feed(header, at: 0)
            }
            #expect(decoder.bufferedBytes == 0)
        }
        // The last length inside the bound is taken as a frame to read.
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        _ = try decoder.feed(MediaBridgeGuestFrames.frame(type: 0x7E, payload: Data(), length: 16_384), at: 0)
        #expect(decoder.isMidFrame)
    }

    @Test func theFramesBeforeAViolationOfTheSameChunkAreKeptAndTheViolationIsStillOnce() throws {
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        let result = MediaBridgeGuestFrames.result(id: 1, status: 0)
        let fed = decoder.feedKeepingEvents(result + Self.hello, at: 1)
        #expect(fed.events == [.result(MediaBridgeResult(commandID: 1, status: .sent))])
        #expect(fed.violation == .helloRepeated)
        // As with `feed`: the decoder is closed, and every later feed gives the same violation.
        let later = decoder.feedKeepingEvents(result, at: 2)
        #expect(later.events.isEmpty && later.violation == .helloRepeated)
        var other = MediaBridgeDecoder()
        _ = try other.feed(Self.hello, at: 0)
        #expect(throws: MediaBridgeViolation.helloRepeated) { _ = try other.feed(result + Self.hello, at: 1) }
        // A chunk without a violation gives its frames and none.
        var clean = MediaBridgeDecoder()
        let ok = clean.feedKeepingEvents(Self.hello + result, at: 0)
        #expect(ok.events.count == 2 && ok.violation == nil)
    }

    @Test func helloIsFirstAndOnceAndNamesTheVersionAsked() throws {
        for first in [now { _ in }, MediaBridgeGuestFrames.result(id: 1, status: 0),
                      MediaBridgeGuestFrames.frame(type: 0x7E, payload: Data([1])),
                      MediaBridgeGuestFrames.artwork(id: 1, width: 1, height: 1)] {
            #expect(violation([first], hello: false) == .helloMissing)
        }
        #expect(violation([Self.hello], hello: true) == .helloRepeated)
        #expect(violation([MediaBridgeGuestFrames.hello(version: 2)], hello: false) == .helloVersion(2))
        #expect(violation([MediaBridgeGuestFrames.hello(version: 0)], hello: false) == .helloVersion(0))
        // HELLO's other fields are carried and bound nothing the host relies on.
        var decoder = MediaBridgeDecoder()
        let events = try decoder.feed(MediaBridgeGuestFrames.hello(side: 9999, flags: 0xDEAD_BEEF), at: 0)
        #expect(events == [.hello(MediaBridgeHello(version: 1, artworkSide: 9999, flags: 0xDEAD_BEEF))])
        // A client that asks for another version takes that one.
        var two = MediaBridgeDecoder(requestedVersion: 2)
        #expect(try two.feed(MediaBridgeGuestFrames.hello(version: 2), at: 0).count == 1)
    }

    // MARK: Bounds of the fields, each side

    @Test func numbersAreHeldToTheirRanges() throws {
        func fine(_ edit: (inout MediaBridgeNowWire) -> Void, _ name: String) throws {
            let result = try decode([now(edit)])
            #expect(result.events.count == 2, "\(name)")
        }
        func refused(_ edit: (inout MediaBridgeNowWire) -> Void, _ expected: MediaBridgeViolation, _ name: String) {
            #expect(violation([now(edit)]) == expected, "\(name)")
        }
        try fine({ $0.state = 0 }, "state 0")
        try fine({ $0.state = 11 }, "state 11")
        refused({ $0.state = 12 }, .field(.state), "state 12")
        refused({ $0.state = 255 }, .field(.state), "state 255")
        try fine({ $0.present = 0 }, "present 0")
        refused({ $0.present = 2 }, .field(.present), "present 2")
        refused({ $0.present = 255 }, .field(.present), "present 255")
        try fine({ $0.position = -1 }, "position -1")
        try fine({ $0.position = 0 }, "position 0")
        try fine({ $0.position = 1_000_000_000_000 }, "position 10^12")
        refused({ $0.position = -2 }, .field(.position), "position -2")
        refused({ $0.position = 1_000_000_000_001 }, .field(.position), "position 10^12+1")
        refused({ $0.position = Int64.min }, .field(.position), "position min")
        refused({ $0.position = Int64.max }, .field(.position), "position max")
        try fine({ $0.duration = -1 }, "duration -1")
        try fine({ $0.duration = 1 }, "duration 1")
        try fine({ $0.duration = 1_000_000_000_000 }, "duration 10^12")
        refused({ $0.duration = 0 }, .field(.duration), "duration 0")
        refused({ $0.duration = -2 }, .field(.duration), "duration -2")
        refused({ $0.duration = 1_000_000_000_001 }, .field(.duration), "duration 10^12+1")
        refused({ $0.duration = Int64.min }, .field(.duration), "duration min")
        try fine({ $0.speed = 16 }, "speed 16")
        try fine({ $0.speed = -16 }, "speed -16")
        try fine({ $0.speed = -0.0 }, "speed -0")
        try fine({ $0.speed = Float.leastNonzeroMagnitude }, "speed denormal")
        refused({ $0.speed = 16.001 }, .field(.speed), "speed 16.001")
        refused({ $0.speed = -16.001 }, .field(.speed), "speed -16.001")
        refused({ $0.speed = .nan }, .field(.speed), "speed NaN")
        refused({ $0.speed = .infinity }, .field(.speed), "speed inf")
        refused({ $0.speed = -.infinity }, .field(.speed), "speed -inf")
        refused({ $0.speed = .greatestFiniteMagnitude }, .field(.speed), "speed max")
        try fine({ $0.playbackType = 0 }, "type 0")
        try fine({ $0.playbackType = 2 }, "type 2")
        refused({ $0.playbackType = 3 }, .field(.playbackType), "type 3")
        refused({ $0.playbackType = 255 }, .field(.playbackType), "type 255")
        try fine({ $0.usage = 65_535; $0.contentType = 65_535 }, "usage and content type at the top")
        try fine({ $0.actions = UInt64.max; $0.serial = UInt32.max; $0.artworkID = UInt32.max }, "actions, serial and id at the top")
    }

    @Test func stringsAndPackagesAreHeldToTheirGrammar() throws {
        func fine(_ edit: (inout MediaBridgeNowWire) -> Void, _ name: String) throws {
            #expect(try decode([now(edit)]).events.count == 2, "\(name)")
        }
        func refused(_ edit: (inout MediaBridgeNowWire) -> Void, _ expected: MediaBridgeViolation, _ name: String) {
            #expect(violation([now(edit)]) == expected, "\(name)")
        }
        try fine({ $0.title = Array(repeating: 0x61, count: 1024) }, "title 1024")
        refused({ $0.title = Array(repeating: 0x61, count: 1025) }, .text(.tooLong), "title 1025")
        refused({ $0.artist = Array(repeating: 0x61, count: 1025) }, .text(.tooLong), "artist 1025")
        refused({ $0.album = Array(repeating: 0x61, count: 1025) }, .text(.tooLong), "album 1025")
        refused({ $0.album = Array(repeating: 0x61, count: 16_000) }, .text(.tooLong), "album 16000")
        try fine({ $0.title = []; $0.artist = []; $0.album = [] }, "empty text")
        try fine({ $0.title = [0, 0x0A, 0x0D, 0x7F, 0x61] }, "controls pass the bound; the sanitiser removes them")

        // Valid UTF-8 at the edges of each length, and every way to be invalid.
        let valid: [[UInt8]] = [
            [0xC2, 0x80], [0xDF, 0xBF], [0xE0, 0xA0, 0x80], [0xE1, 0x80, 0x80], [0xEC, 0xBF, 0xBF], [0xED, 0x9F, 0xBF],
            [0xEE, 0x80, 0x80], [0xEF, 0xBF, 0xBF], [0xF0, 0x90, 0x80, 0x80], [0xF3, 0xBF, 0xBF, 0xBF], [0xF4, 0x8F, 0xBF, 0xBF],
        ]
        for bytes in valid { try fine({ $0.title = bytes }, "valid \(bytes)") }
        let invalid: [[UInt8]] = [
            [0x80], [0xBF], [0xC0, 0x80], [0xC1, 0xBF], [0xC2], [0xC2, 0x41], [0xE0, 0x80, 0x80], [0xE0, 0x9F, 0xBF],
            [0xE2, 0x82], [0xE2, 0x82, 0x41], [0xED, 0xA0, 0x80], [0xED, 0xBF, 0xBF], [0xF0, 0x80, 0x80, 0x80],
            [0xF0, 0x8F, 0xBF, 0xBF], [0xF4, 0x90, 0x80, 0x80], [0xF5, 0x80, 0x80, 0x80], [0xF8, 0x88, 0x80, 0x80, 0x80],
            [0xFE], [0xFF], [0x61, 0xF0, 0x9F, 0x8E], [0xC3, 0x28], [0xA0, 0xA1],
        ]
        for bytes in invalid { refused({ $0.artist = bytes }, .text(.invalidUTF8), "invalid \(bytes)") }
        // The same verdict as the standard library's, over every one-, two- and
        // three-byte string of interesting bytes.
        let alphabet: [UInt8] = [0x00, 0x41, 0x7F, 0x80, 0x9F, 0xA0, 0xBF, 0xC0, 0xC2, 0xDF, 0xE0, 0xED, 0xEF, 0xF0, 0xF4, 0xF5, 0xFF]
        for a in alphabet {
            for b in alphabet {
                for c in alphabet {
                    for bytes in [[a], [a, b], [a, b, c], [a, b, c, a]] {
                        let standard = String(validating: bytes, as: UTF8.self) != nil
                        #expect(StrictUTF8.isValid(bytes[...]) == standard, "\(bytes)")
                    }
                }
            }
        }

        try fine({ $0.package = Array(("a." + String(repeating: "b", count: 253)).utf8) }, "package 255")
        refused({ $0.package = Array(("a." + String(repeating: "b", count: 254)).utf8) }, .package, "package 256")
        refused({ $0.package = [] }, .package, "package empty")
        for bad in ["1abc", "a..b", ".a", "a.", "a.1b", "a-b", "a b", "a/b", "é", "a\u{0}b", "a.b c"] {
            refused({ $0.package = Array(bad.utf8) }, .package, "package \(bad)")
        }
        for good in ["a", "_", "a.b", "a_b.c1", "A.B", "_1.__2", "com.example.player"] {
            try fine({ $0.package = Array(good.utf8) }, "package \(good)")
        }
        refused({ $0.package = [0xFF, 0xFE] }, .package, "package not UTF-8")
    }

    @Test func aPayloadIsExactlyItsFields() throws {
        let valid = now { _ in }
        #expect(try decode([valid]).events.count == 2)
        // One byte after the last field.
        #expect(violation([now { $0.trailing = [0] }]) == .layout(type: 2))
        // Cut anywhere before its end: the header says the rest is coming and
        // the string fields cannot be read.
        var wire = MediaBridgeNowWire()
        let payload = wire.payload()
        for cut in 5..<payload.count {
            let short = MediaBridgeGuestFrames.frame(type: 0x02, payload: Data(payload.prefix(cut)))
            #expect(violation([short]) != nil, "payload cut at \(cut)")
        }
        // A string whose length says more than the payload has.
        wire.package = Array("org.example.player".utf8)
        var broken = wire.payload()
        broken[5] = 0xFF
        broken[6] = 0x00
        #expect(violation([MediaBridgeGuestFrames.frame(type: 0x02, payload: broken)]) == .layout(type: 2))
        // Absent ends the payload.
        #expect(violation([now { $0.present = 0; $0.trailing = [1, 2] }]) == .layout(type: 2))
        // The fixed-size frames.
        for length in [0, 4, 6, 9] {
            #expect(violation([MediaBridgeGuestFrames.frame(type: 0x04, payload: Data(repeating: 0, count: length))]) == .layout(type: 4))
        }
        for length in [0, 7, 9, 16] {
            #expect(violation([MediaBridgeGuestFrames.frame(type: 0x01, payload: Data(repeating: 0, count: length))], hello: false) == .layout(type: 1))
        }
    }

    @Test func aPicturesPrefixAndLengthAreCheckedBeforeItsPixelsAreHeld() throws {
        func picture(id: UInt32 = 1, width: UInt16, height: UInt16, pixels: Int? = nil) -> Data {
            MediaBridgeGuestFrames.artwork(id: id, width: width, height: height, pixels: pixels)
        }
        #expect(try decode([picture(width: 1, height: 1)]).events.count == 2)
        #expect(try decode([picture(width: 512, height: 512)]).events.count == 2)
        #expect(try decode([picture(width: 512, height: 1)]).events.count == 2)
        #expect(try decode([picture(width: 1, height: 512)]).events.count == 2)
        #expect(violation([picture(width: 513, height: 1, pixels: 513 * 4)]) == .artwork(.side))
        #expect(violation([picture(width: 1, height: 513, pixels: 513 * 4)]) == .artwork(.side))
        #expect(violation([picture(width: 0, height: 1, pixels: 0)]) == .artwork(.side))
        #expect(violation([picture(width: 1, height: 0, pixels: 0)]) == .artwork(.side))
        #expect(violation([picture(width: 65_535, height: 65_535, pixels: 4)]) == .artwork(.side))
        #expect(violation([picture(id: 0, width: 1, height: 1)]) == .artwork(.id))
        #expect(violation([picture(width: 2, height: 2, pixels: 15)]) == .artwork(.length))
        #expect(violation([picture(width: 2, height: 2, pixels: 17)]) == .artwork(.length))
        #expect(violation([picture(width: 512, height: 512, pixels: 512 * 512 * 4 - 1)]) == .artwork(.length))
        #expect(violation([picture(width: 1, height: 1, pixels: 0)]) == .artwork(.length))
        // A length that does not match is refused on the prefix: the pixels
        // are never held. 8 bytes in, the decoder holds the prefix and no more.
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        let wrong = picture(width: 512, height: 512, pixels: 100)
        #expect(throws: MediaBridgeViolation.artwork(.length)) { _ = try decoder.feed(wrong, at: 0) }
        #expect(decoder.bufferedBytes == 0)
        // Pixels are held only for a picture whose prefix passed: at most
        // 8 + 512 * 512 * 4 bytes, whatever the chunking.
        var held = MediaBridgeDecoder()
        _ = try held.feed(Self.hello, at: 0)
        let max = picture(width: 512, height: 512)
        var largest = 0
        for offset in stride(from: 0, to: max.count, by: 4093) {
            _ = try held.feed(max[offset..<Swift.min(offset + 4093, max.count)], at: 0)
            largest = Swift.max(largest, held.bufferedBytes)
        }
        #expect(largest <= MediaBridgeProtocol.maxArtworkPayload)
        #expect(held.bufferedBytes == 0)
    }

    // MARK: Rates and floods

    @Test func aPictureOverTheRatesIsRefusedUnreadAndTheIconStandsForAMinute() throws {
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        func kinds(_ events: [MediaBridgeEvent]) -> [String] {
            events.map { event in
                switch event {
                case .artwork(let art): "picture \(art.id)"
                case .artworkRefused: "refused"
                default: "other"
                }
            }
        }
        // The host takes 90 pictures in a minute, with no gap required between two: they come at 20 a second.
        var taken = 0
        for index in 0..<90 {
            let frame = MediaBridgeGuestFrames.artwork(id: UInt32(index + 1), width: 4, height: 4)
            taken += kinds(try decoder.feed(frame, at: 100 + Double(index) * 0.05)).filter { $0.hasPrefix("picture") }.count
        }
        #expect(taken == 90)
        // The 91st is refused, and its pixels are counted off, not held.
        let again = MediaBridgeGuestFrames.artwork(id: 200, width: 64, height: 64)
        var refusedHeld = 0
        var refusals = 0
        for offset in stride(from: 0, to: again.count, by: 512) {
            let events = try decoder.feed(again[offset..<min(offset + 512, again.count)], at: 105)
            refusals += events.filter { $0 == .artworkRefused }.count
            refusedHeld = max(refusedHeld, decoder.bufferedBytes)
        }
        #expect(refusals == 1)
        #expect(refusedHeld <= 8)
        // Nothing is taken for 60 s from the refusal, however far apart pictures come.
        #expect(kinds(try decoder.feed(MediaBridgeGuestFrames.artwork(id: 3, width: 4, height: 4), at: 130)) == ["refused"])
        #expect(kinds(try decoder.feed(MediaBridgeGuestFrames.artwork(id: 3, width: 4, height: 4), at: 166)) == ["picture 3"])
    }

    @Test func picturesThatArriveInABunchAreTakenWithinTheCountAndTheBytes() throws {
        // The tool writes a picture a second at most; frames reach the host in bunches (the tool's
        // windows are booked late, and adb and the transport buffer): five in 820 ms, then one a second.
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        var taken = 0
        var refused = 0
        func feed(_ id: UInt32, at now: Double) throws {
            for event in try decoder.feed(MediaBridgeGuestFrames.artwork(id: id, width: 128, height: 128), at: now) {
                if case .artwork = event { taken += 1 }
                if case .artworkRefused = event { refused += 1 }
            }
        }
        for (index, at) in [0.0, 0.07, 0.14, 0.16, 0.82].enumerated() { try feed(UInt32(index + 1), at: 1000 + at) }
        for second in 1...55 { try feed(UInt32(second + 5), at: 1000.82 + Double(second)) }
        #expect(taken == 60 && refused == 0, "taken \(taken), refused \(refused)")
    }

    @Test func theRefusalIsReportedWhereItHappens() throws {
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        // The tool's 4 MiB and 2 MiB more: five pictures of the largest size come to 5 MiB + 40, the sixth
        // passes 6 MiB. They arrive within a tenth of a second of each other: no gap is required.
        for index in 0..<5 {
            let events = try decoder.feed(
                MediaBridgeGuestFrames.artwork(id: UInt32(index + 1), width: 512, height: 512), at: 10 + Double(index) * 0.02)
            #expect(events.count == 1 && events.first != .artworkRefused)
        }
        let events = try decoder.feed(MediaBridgeGuestFrames.artwork(id: 6, width: 512, height: 512), at: 10.1)
        #expect(events == [.artworkRefused])
        #expect(!decoder.isMidFrame)
    }

    @Test func aMinutesPicturesAreHeldToTheHostsBytes() throws {
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        var taken = 0
        var refused = 0
        // Spread over the minute, pictures of the largest size pass the budget at the sixth.
        for index in 0..<6 {
            let frame = MediaBridgeGuestFrames.artwork(id: UInt32(index + 1), width: 512, height: 512)
            for event in try decoder.feed(frame, at: 1000 + Double(index) * 5) {
                if case .artwork = event { taken += 1 }
                if case .artworkRefused = event { refused += 1 }
            }
        }
        #expect(taken == 5 && refused == 1)
        // 128 x 128 x 4 is 64 KiB: 60 pictures in 60 s are 3.75 MiB, which fits.
        var small = MediaBridgeDecoder()
        _ = try small.feed(Self.hello, at: 0)
        var total = 0
        for index in 0..<60 {
            let frame = MediaBridgeGuestFrames.artwork(id: UInt32(index + 1), width: 128, height: 128)
            for event in try small.feed(frame, at: 2000 + Double(index) * 1.0) {
                if case .artwork = event { total += 1 }
            }
        }
        #expect(total == 60)
        // The window slides: a minute after the first of the largest, their bytes no longer count.
        var slid = MediaBridgeDecoder()
        _ = try slid.feed(Self.hello, at: 0)
        for index in 0..<5 {
            _ = try slid.feed(MediaBridgeGuestFrames.artwork(id: UInt32(index + 1), width: 512, height: 512), at: 3000 + Double(index))
        }
        let later = try slid.feed(MediaBridgeGuestFrames.artwork(id: 9, width: 512, height: 512), at: 3004.5)
        #expect(later == [.artworkRefused])
        let after = try slid.feed(MediaBridgeGuestFrames.artwork(id: 10, width: 512, height: 512), at: 3066)
        #expect(after.count == 1 && after.first != .artworkRefused)
    }

    @Test func aStreamThatWritesMoreThanTheHostTakesIsEnded() throws {
        // Too many frames at once.
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        var thrown: MediaBridgeViolation?
        var count = 0
        let result = MediaBridgeGuestFrames.result(id: 1, status: 0)
        while thrown == nil, count < 1000 {
            do { _ = try decoder.feed(result, at: 50) } catch let error as MediaBridgeViolation { thrown = error }
            count += 1
        }
        #expect(thrown == .flood(.frames))
        #expect(count <= 66, "ended after \(count) frames")
        // The rate the tool really writes at never trips it: four NOW, a
        // picture and eight RESULT in every second, for a long time.
        var steady = MediaBridgeDecoder()
        _ = try steady.feed(Self.hello, at: 0)
        for second in 0..<300 {
            let base = 1000 + Double(second)
            for slot in 0..<4 { _ = try steady.feed(now { $0.serial = UInt32(second * 4 + slot) }, at: base + Double(slot) * 0.25) }
            for slot in 0..<8 { _ = try steady.feed(MediaBridgeGuestFrames.result(id: UInt32(slot), status: 0), at: base + Double(slot) / 8) }
        }
        // Too many bytes: pictures that the rates refuse still cost their length.
        var heavy = MediaBridgeDecoder()
        _ = try heavy.feed(Self.hello, at: 0)
        var bytesThrown: MediaBridgeViolation?
        var sent = 0
        while bytesThrown == nil, sent < 20 {
            do {
                _ = try heavy.feed(MediaBridgeGuestFrames.artwork(id: UInt32(sent + 1), width: 512, height: 512), at: 5)
            } catch let error as MediaBridgeViolation { bytesThrown = error }
            sent += 1
        }
        #expect(bytesThrown == .flood(.bytes))
        #expect(sent == 8, "the eighth picture of a burst passes 8 MiB: \(sent)")
    }

    @Test func aStreamOfNowFramesFasterThanTheHostAllowsIsEnded() throws {
        // A burst of 32 passes (eight seconds of the tool's own rate arriving at once), the next ends it.
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        var count = 0
        var thrown: MediaBridgeViolation?
        while thrown == nil, count < 1000 {
            do { _ = try decoder.feed(now { $0.serial = UInt32(count) }, at: 50) } catch let error as MediaBridgeViolation { thrown = error }
            count += 1
        }
        #expect(thrown == .flood(.nowFrames))
        #expect(count == 33, "ended after \(count) frames")
        // Sustained 10 a second ends it too, well inside a minute; 8 a second does not.
        var fast = MediaBridgeDecoder()
        _ = try fast.feed(Self.hello, at: 0)
        var endedAt: Int?
        for index in 0..<600 where endedAt == nil {
            do { _ = try fast.feed(now { $0.serial = UInt32(index) }, at: 100 + Double(index) / 10) } catch { endedAt = index }
        }
        #expect(endedAt != nil && endedAt! < 400, "ended at \(String(describing: endedAt))")
        var allowed = MediaBridgeDecoder()
        _ = try allowed.feed(Self.hello, at: 0)
        for index in 0..<600 { _ = try allowed.feed(now { $0.serial = UInt32(index) }, at: 100 + Double(index) / 8) }
        // The tool's own rates, with the bunching a real stream showed (five in 820 ms), never end it.
        var real = MediaBridgeDecoder()
        _ = try real.feed(Self.hello, at: 0)
        var serial: UInt32 = 0
        for second in 0..<300 {
            let base = 1000 + Double(second)
            for slot in [0.0, 0.07, 0.14, 0.16, 0.82] where second % 4 == 0 {
                _ = try real.feed(now { $0.serial = serial }, at: base + slot)
                serial += 1
            }
            if second % 4 != 0 {
                for slot in 0..<4 {
                    _ = try real.feed(now { $0.serial = serial }, at: base + Double(slot) * 0.25)
                    serial += 1
                }
            }
        }
    }

    @Test func anEndlessStreamOfSkippedFramesEndsTheStream() throws {
        var decoder = MediaBridgeDecoder()
        _ = try decoder.feed(Self.hello, at: 0)
        let frame = MediaBridgeGuestFrames.frame(type: 0x70, payload: Data([1, 2, 3]))
        var skipped = 0
        var thrown: MediaBridgeViolation?
        var clock = 0.0
        while thrown == nil, skipped < 10_000 {
            do {
                // One a second: far inside the frame rate, and still the end.
                skipped += try decoder.feed(frame, at: clock).count
                clock += 1
            } catch let error as MediaBridgeViolation { thrown = error }
        }
        #expect(thrown == .flood(.unknownFrames))
        #expect(skipped >= 16 && skipped <= 24, "ended after \(skipped) skipped frames")
        // A few in a minute are what a later version of the tool may write.
        var calm = MediaBridgeDecoder()
        _ = try calm.feed(Self.hello, at: 0)
        for index in 0..<10 { _ = try calm.feed(frame, at: Double(index) * 60) }
    }

    @Test func aFrameThatHasBegunIsKnownToTheCaller() throws {
        var decoder = MediaBridgeDecoder()
        #expect(!decoder.isMidFrame && decoder.frameStartedAt == nil)
        let frame = MediaBridgeGuestFrames.hello()
        _ = try decoder.feed(frame.prefix(3), at: 40)
        #expect(decoder.isMidFrame && decoder.frameStartedAt == 40)
        _ = try decoder.feed(frame.dropFirst(3).prefix(8), at: 43)
        #expect(decoder.isMidFrame && decoder.frameStartedAt == 40)
        _ = try decoder.feed(frame.dropFirst(11), at: 44)
        #expect(!decoder.isMidFrame && decoder.sawHello && decoder.frameStartedAt == nil)
        // The caller closes a stream that stalled: nothing more is read.
        var stalled = MediaBridgeDecoder()
        _ = try stalled.feed(frame.prefix(5), at: 0)
        stalled.fail(.stalled)
        #expect(stalled.failure == .stalled && stalled.bufferedBytes == 0 && !stalled.isMidFrame)
        #expect(throws: MediaBridgeViolation.stalled) { _ = try stalled.feed(frame.dropFirst(5), at: 1) }
    }

    // MARK: Seeded fuzz

    @Test func randomBytesNeverTrapBlockOrGrowTheDecoder() throws {
        var generator = SeededGenerator(seed: 0xB1D6E)
        var violations = 0
        var decodedFrames = 0
        for round in 0..<600 {
            var decoder = MediaBridgeDecoder()
            // Half the rounds begin with a good HELLO, so that the rest is read.
            var bytes = round % 2 == 0 ? Self.hello : Data()
            // Pieces of structure and pieces of noise.
            for _ in 0..<Int.random(in: 1...12, using: &generator) {
                switch Int.random(in: 0..<6, using: &generator) {
                case 0:
                    bytes.append(Data((0..<Int.random(in: 0...64, using: &generator)).map { _ in UInt8.random(in: 0...255, using: &generator) }))
                case 1:
                    bytes.append(now { $0.serial = UInt32.random(in: 0...UInt32.max, using: &generator) })
                case 2:
                    bytes.append(MediaBridgeGuestFrames.result(id: UInt32.random(in: 0...9, using: &generator), status: UInt8.random(in: 0...5, using: &generator)))
                case 3:
                    bytes.append(MediaBridgeGuestFrames.artwork(id: UInt32.random(in: 0...3, using: &generator), width: UInt16.random(in: 0...20, using: &generator), height: UInt16.random(in: 0...20, using: &generator), pixels: Int.random(in: 0...1700, using: &generator)))
                case 4:
                    bytes.append(MediaBridgeGuestFrames.frame(type: UInt8.random(in: 0...255, using: &generator), payload: Data(repeating: 7, count: Int.random(in: 0...50, using: &generator)), reserved: UInt8.random(in: 0...1, using: &generator), length: nil))
                default:
                    // A valid frame with one byte changed.
                    var frame = now { _ in }
                    frame[Int.random(in: 0..<frame.count, using: &generator)] = UInt8.random(in: 0...255, using: &generator)
                    bytes.append(frame)
                }
            }
            var offset = 0
            var failed: MediaBridgeViolation?
            while offset < bytes.count {
                let take = min(Int.random(in: 1...90, using: &generator), bytes.count - offset)
                do {
                    decodedFrames += try decoder.feed(bytes[offset..<(offset + take)], at: Double(round)).count
                } catch let error as MediaBridgeViolation {
                    failed = error
                    violations += 1
                    break
                }
                #expect(decoder.bufferedBytes <= MediaBridgeProtocol.maxArtworkPayload + 8)
                offset += take
            }
            if let failed {
                #expect(decoder.bufferedBytes == 0 && !decoder.isMidFrame)
                #expect(throws: failed) { _ = try decoder.feed(Data([0]), at: 1e9) }
            }
        }
        #expect(violations > 100 && decodedFrames > 100, "\(violations) violations, \(decodedFrames) frames")
    }

    @Test func theVerdictOfAStreamDoesNotDependOnHowItIsCut() throws {
        var generator = SeededGenerator(seed: 0x51C0DE)
        for round in 0..<300 {
            var stream = Self.hello
            for _ in 0..<Int.random(in: 1...6, using: &generator) {
                if Bool.random(using: &generator) {
                    stream.append(now {
                        $0.title = Array(repeating: 0xC3, count: Int.random(in: 0...3, using: &generator))
                            + Array("ok".utf8)
                        $0.state = UInt8.random(in: 0...13, using: &generator)
                    })
                } else {
                    stream.append(MediaBridgeGuestFrames.result(id: UInt32(round), status: UInt8.random(in: 0...4, using: &generator)))
                }
            }
            func run(_ pieces: [Data]) -> (events: [MediaBridgeEvent], failure: MediaBridgeViolation?) {
                var decoder = MediaBridgeDecoder()
                var events: [MediaBridgeEvent] = []
                for piece in pieces {
                    do { events += try decoder.feed(piece, at: 1) } catch let error as MediaBridgeViolation {
                        return (events, error)
                    } catch { return (events, .stalled) }
                }
                return (events, nil)
            }
            let whole = run([stream])
            var pieces: [Data] = []
            var offset = 0
            while offset < stream.count {
                let take = min(Int.random(in: 1...30, using: &generator), stream.count - offset)
                pieces.append(stream[offset..<(offset + take)])
                offset += take
            }
            let cut = run(pieces)
            #expect(whole.failure == cut.failure, "round \(round)")
            if whole.failure == nil { #expect(whole.events == cut.events, "round \(round)") }
        }
    }

    @Test func aStreamThatStopsMidFrameLeavesTheDecoderWaitingAndHoldingLittle() throws {
        var generator = SeededGenerator(seed: 5)
        for _ in 0..<100 {
            var decoder = MediaBridgeDecoder()
            _ = try decoder.feed(Self.hello, at: 0)
            let frame = now { $0.title = Array(repeating: 0x61, count: Int.random(in: 0...1024, using: &generator)) }
            let cut = Int.random(in: 1..<frame.count, using: &generator)
            _ = try decoder.feed(frame.prefix(cut), at: 3)
            #expect(decoder.isMidFrame)
            #expect(decoder.bufferedBytes <= MediaBridgeProtocol.maxPayload + 8)
        }
    }
}
