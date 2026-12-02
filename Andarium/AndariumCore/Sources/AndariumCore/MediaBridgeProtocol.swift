// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The wire of the image's media reader tool, `kernarium_media`, protocol
/// version 1: the host's side. The single statement of the format and of every
/// bound is the header of `tests/unit/andarium/fixtures/media-bridge-golden-frames.txt`,
/// which the tool's own test reads too.
///
/// The tool runs in a guest that applications and, on a rooted guest, the
/// person control, so every byte it writes is hostile, HELLO or not. The
/// decoder below is the boundary: it enforces every bound of the golden
/// header again, independently of the tool, before it allocates for a frame
/// and before anything it read reaches the policy. A violation ends the
/// stream (`MediaBridgeViolation`); it never traps and never waits.
public enum MediaBridgeProtocol {
    /// The version this client speaks, and the one it asks the tool for.
    public static let version = 1
    /// The versions this client speaks (`MediaPassthrough.clientVersions`). A
    /// client that speaks more asks for the smaller of its own highest and the
    /// image's.
    public static let versions = 1...1

    /// What the host runs as the adb shell user. The tool lives exactly as long
    /// as this stream.
    public static func startCommand(version: Int = MediaBridgeProtocol.version) -> String {
        "kernarium_media serve \(version)"
    }

    public static let headerSize = 8
    static let magic0: UInt8 = 0x4B  // K
    static let magic1: UInt8 = 0x4D  // M

    enum FrameType {
        static let hello: UInt8 = 0x01
        static let now: UInt8 = 0x02
        static let artwork: UInt8 = 0x03
        static let result: UInt8 = 0x04
        static let command: UInt8 = 0x81
    }

    // MARK: Bounds of the golden header

    /// The payload of every frame but ARTWORK, in both directions.
    public static let maxPayload = 16 * 1024
    /// A picture's width and height.
    public static let maxArtworkSide = 512
    /// An ARTWORK payload: id, width and height, then the pixels.
    public static let maxArtworkPayload = 8 + maxArtworkSide * maxArtworkSide * 4
    /// A string's UTF-8 bytes.
    public static let maxString = 1024
    /// A package name's bytes.
    public static let maxPackage = MediaSession.packageLimit
    public static let maxState = 11
    /// The largest position or duration, in milliseconds.
    public static let maxMs: Int64 = 1_000_000_000_000
    public static let maxSpeed: Float = 16

    // MARK: Rates of the golden header

    /// The host applies at most four NOW a second, the newest winning. This is
    /// the rate the host acts at, not a gap it requires between arrivals:
    /// frames written 250 ms apart can arrive closer together, and one that
    /// arrives early waits for its turn and is replaced by a newer one.
    public static let nowApplyInterval = 0.25
    /// What the tool is held to take of pictures in any minute (the golden
    /// header's figure), which the host's own bounds below allow for.
    public static let artworkBytesPerMinute = 4 * 1024 * 1024
    /// The host shows the application's icon this long after it refused a
    /// picture, and takes none meanwhile.
    public static let artworkRefusalWindow = 60.0

    // MARK: The host's own bounds on what a stream may cost

    /// Pictures the host takes in any 60 s: the tool's at most one a second,
    /// and half as many again for the frames that arrive in a bunch. There is
    /// no minimum gap between two pictures, only this count and the bytes.
    public static let hostArtworkPicturesPerMinute = 90
    /// Picture payload bytes the host takes in any 60 s: the tool's 4 MiB and
    /// 2 MiB more, which is what a bunch of the largest pictures can add. Over
    /// either figure a picture is refused unread and the icon stands.
    public static let hostArtworkBytesPerMinute = 6 * 1024 * 1024

    /// NOW frames: the tool writes at most 4 a second. The bucket allows a
    /// burst of 32 (eight seconds of the tool's own rate, which a stalled
    /// transport delivers at once) and 8 a second on average, twice the tool's;
    /// over this the stream ends.
    static let nowBucket = FloodBucket(capacity: 32, perSecond: 8)
    /// Frames of any kind: the tool writes at most 4 NOW, 1 ARTWORK and 8
    /// RESULT in a second. Over this the stream ends.
    static let frameBucket = FloodBucket(capacity: 64, perSecond: 32)
    /// Payload and header bytes of any kind, skipped and refused ones too: the
    /// tool's own rates come to about 85 KiB a second. A burst of five
    /// pictures of the largest size fits, and a sustained 256 KiB a second
    /// (15 MiB a minute, over three times what the tool may write) ends the
    /// stream.
    static let byteBucket = FloodBucket(capacity: 8 * 1024 * 1024, perSecond: 256 * 1024)
    /// Frames of a type this version does not know: the tool writes none.
    static let unknownBucket = FloodBucket(capacity: 16, perSecond: 16.0 / 60.0)
}

/// What a stream said that breaks the protocol. The host closes the stream, and
/// no frame it carried after that is read.
public enum MediaBridgeViolation: Error, Equatable, Sendable {
    /// The magic is not `K` `M`.
    case badMagic
    /// The reserved byte is not 0.
    case badReserved
    /// The announced payload is over the bound of its type (16 KiB, or the
    /// largest picture for ARTWORK), whatever the type: an unknown type too.
    case payloadTooLarge(type: UInt8, length: UInt32)
    /// The payload is not exactly its fields: one is missing, or bytes follow
    /// them.
    case layout(type: UInt8)
    /// The first frame is not HELLO.
    case helloMissing
    /// A second HELLO.
    case helloRepeated
    /// HELLO names another version than the one the host asked for.
    case helloVersion(Int)
    /// A field outside its range.
    case field(Field)
    case text(Text)
    /// The package is not a package name: ASCII, dot-separated segments of
    /// letters, digits and underscores, at most 255 bytes.
    case package
    case artwork(Artwork)
    /// The stream wrote more than the host takes (`MediaBridgeProtocol.frameBucket`
    /// and the others).
    case flood(Flood)
    /// A frame did not complete in its time, or the stream ended inside one,
    /// or HELLO did not come.
    case stalled

    public enum Field: Equatable, Sendable {
        case present, state, position, duration, speed, playbackType, resultStatus
    }

    public enum Text: Equatable, Sendable {
        /// A string over 1024 bytes.
        case tooLong
        /// Not valid UTF-8: a stray or truncated byte, an overlong form, a
        /// surrogate, or a code point above U+10FFFF.
        case invalidUTF8
    }

    public enum Artwork: Equatable, Sendable {
        /// The id is 0, which names no picture.
        case id
        /// A width or height outside 1 to 512.
        case side
        /// The payload is not 8 + width * height * 4 bytes.
        case length
    }

    public enum Flood: Equatable, Sendable {
        case frames, bytes, unknownFrames, nowFrames
        /// More standard error than the host takes (`AdbInteractiveShell.stderrLimit`).
        case standardError
        /// More messages that carry no media than the host takes: empty and
        /// unknown packets, acknowledgements nobody awaits, other streams'.
        case transport
    }
}

// MARK: - Decoded frames

public struct MediaBridgeHello: Equatable, Sendable {
    public var version: Int
    /// The longest picture side the tool says it writes. The host holds every
    /// picture to 512 whatever this says.
    public var artworkSide: Int
    public var flags: UInt32

    public init(version: Int, artworkSide: Int, flags: UInt32) {
        self.version = version
        self.artworkSide = artworkSide
        self.flags = flags
    }
}

/// The whole state of the session the tool follows, or none. Every field is the
/// application's, within the bounds the decoder checked; the text is what the
/// application wrote, which the sanitiser (`MediaText`) cleans before anything
/// shows it.
public struct MediaBridgeNow: Equatable, Sendable {
    public struct Playing: Equatable, Sendable {
        public var package: String
        public var state: Int
        public var positionMs: Int64
        public var speed: Float
        public var actions: UInt64
        public var usage: Int
        public var contentType: Int
        public var playbackType: Int
        public var title: String
        public var artist: String
        public var album: String
        public var durationMs: Int64
        public var artworkID: UInt32

        public init(
            package: String, state: Int, positionMs: Int64, speed: Float, actions: UInt64, usage: Int,
            contentType: Int, playbackType: Int, title: String, artist: String, album: String, durationMs: Int64,
            artworkID: UInt32
        ) {
            self.package = package
            self.state = state
            self.positionMs = positionMs
            self.speed = speed
            self.actions = actions
            self.usage = usage
            self.contentType = contentType
            self.playbackType = playbackType
            self.title = title
            self.artist = artist
            self.album = album
            self.durationMs = durationMs
            self.artworkID = artworkID
        }
    }

    /// The tool's count of its NOW frames, from 0, wrapping at 2^32.
    public var serial: UInt32
    /// nil when no session qualifies.
    public var session: Playing?

    public init(serial: UInt32, session: Playing?) {
        self.serial = serial
        self.session = session
    }
}

/// A picture: straight RGBA8888, row by row, `width * height * 4` bytes.
public struct MediaBridgeArtwork: Equatable, Sendable {
    public var id: UInt32
    public var width: Int
    public var height: Int
    public var rgba: Data

    public init(id: UInt32, width: Int, height: Int, rgba: Data) {
        self.id = id
        self.width = width
        self.height = height
        self.rgba = rgba
    }
}

public struct MediaBridgeResult: Equatable, Sendable {
    public enum Status: UInt8, Equatable, Sendable {
        /// The platform call returned; the application may still ignore it.
        case sent = 0
        case noSuchSession = 1
        case notSupported = 2
        case failed = 3
    }

    public var commandID: UInt32
    public var status: Status

    public init(commandID: UInt32, status: Status) {
        self.commandID = commandID
        self.status = status
    }
}

/// What the decoder hands on: only frames that passed every bound.
public enum MediaBridgeEvent: Equatable, Sendable {
    case hello(MediaBridgeHello)
    case now(MediaBridgeNow)
    case artwork(MediaBridgeArtwork)
    /// A picture over the host's rates: its bytes were skipped unread, and the
    /// application's icon stands for 60 s (`MediaBridgeProtocol.artworkRefusalWindow`).
    case artworkRefused
    case result(MediaBridgeResult)
    /// A frame of a type this version does not know, within the bound: skipped.
    case skipped(type: UInt8)
}

/// A command of the host to the tool.
public struct MediaBridgeCommand: Equatable, Sendable {
    public static let play: UInt8 = 1
    public static let pause: UInt8 = 2
    public static let toggle: UInt8 = 3
    public static let next: UInt8 = 4
    public static let previous: UInt8 = 5
    public static let seek: UInt8 = 6
    public static let skipForward: UInt8 = 7
    public static let skipBackward: UInt8 = 8
    public static let stop: UInt8 = 9

    public var id: UInt32
    public var op: UInt8
    /// Milliseconds, read for a seek only.
    public var argument: Int64
    public var package: String

    public init(id: UInt32, op: UInt8, argument: Int64 = 0, package: String) {
        self.id = id
        self.op = op
        self.argument = argument
        self.package = package
    }

    /// The tool's op and argument for what the host asks of the session. The
    /// toggle is decided from the host's state before the ask, so the host
    /// never sends op 3. A seek goes inside the range the tool accepts.
    public init(id: UInt32, asking op: AndroidMediaOp, of package: String) {
        let code: UInt8
        var argument: Int64 = 0
        switch op {
        case .play: code = Self.play
        case .pause: code = Self.pause
        case .next: code = Self.next
        case .previous: code = Self.previous
        case .fastForward: code = Self.skipForward
        case .rewind: code = Self.skipBackward
        case .stop: code = Self.stop
        case .seek(let positionMs):
            code = Self.seek
            argument = min(max(positionMs, 0), MediaBridgeProtocol.maxMs)
        }
        self.init(id: id, op: code, argument: argument, package: package)
    }
}

public enum MediaBridgeEncoder {
    /// The frame for `command`, or nil when its package is longer than the
    /// protocol allows (the host sends the package of the session it shows,
    /// which the decoder bounded). No other check: the golden frames include
    /// commands that the tool refuses.
    public static func frame(for command: MediaBridgeCommand) -> Data? {
        let name = Array(command.package.utf8)
        guard name.count <= MediaBridgeProtocol.maxPackage else { return nil }
        var payload = Data(capacity: 15 + name.count)
        payload.appendLittleEndian(command.id)
        payload.append(command.op)
        payload.appendLittleEndian(UInt64(bitPattern: command.argument))
        payload.append(UInt8(name.count & 0xFF))
        payload.append(UInt8(name.count >> 8))
        payload.append(contentsOf: name)
        var data = Data(capacity: MediaBridgeProtocol.headerSize + payload.count)
        data.append(contentsOf: [
            MediaBridgeProtocol.magic0, MediaBridgeProtocol.magic1, MediaBridgeProtocol.FrameType.command, 0,
        ])
        data.appendLittleEndian(UInt32(payload.count))
        data.append(payload)
        return data
    }
}

// MARK: - Strict UTF-8

enum StrictUTF8 {
    /// Whether `bytes` are well-formed UTF-8 as Unicode defines it (table
    /// 3-7): no overlong form, no surrogate (ED A0..BF), nothing above
    /// U+10FFFF, no stray or truncated sequence. NUL is valid.
    static func isValid(_ bytes: ArraySlice<UInt8>) -> Bool {
        var index = bytes.startIndex
        let end = bytes.endIndex
        func continuation(_ at: Int, in range: ClosedRange<UInt8> = 0x80...0xBF) -> Bool {
            at < end && range.contains(bytes[at])
        }
        while index < end {
            let lead = bytes[index]
            switch lead {
            case 0x00...0x7F:
                index += 1
            case 0xC2...0xDF:
                guard continuation(index + 1) else { return false }
                index += 2
            case 0xE0...0xEF:
                let second: ClosedRange<UInt8> = lead == 0xE0 ? 0xA0...0xBF : (lead == 0xED ? 0x80...0x9F : 0x80...0xBF)
                guard continuation(index + 1, in: second), continuation(index + 2) else { return false }
                index += 3
            case 0xF0...0xF4:
                let second: ClosedRange<UInt8> = lead == 0xF0 ? 0x90...0xBF : (lead == 0xF4 ? 0x80...0x8F : 0x80...0xBF)
                guard continuation(index + 1, in: second), continuation(index + 2), continuation(index + 3) else {
                    return false
                }
                index += 4
            default:
                return false
            }
        }
        return true
    }
}

// MARK: - Flood control

/// A token bucket on the stream's own clock: `capacity` units at most, and
/// `perSecond` more each second.
struct FloodBucket: Equatable, Sendable {
    var capacity: Double
    var perSecond: Double
    private var level: Double
    private var last: Double?

    init(capacity: Double, perSecond: Double) {
        self.capacity = capacity
        self.perSecond = perSecond
        level = capacity
    }

    /// Takes `amount` at `now`; false when the bucket does not hold it (and
    /// nothing is taken).
    mutating func take(_ amount: Double, at now: Double) -> Bool {
        if let last { level = min(capacity, level + max(now - last, 0) * perSecond) }
        last = now
        guard amount <= level else { return false }
        level -= amount
        return true
    }
}

// MARK: - The decoder

/// Reads the tool's frames out of the bytes of its stream, as they arrive, in
/// any chunking. It holds at most one frame: a header, and a payload of at most
/// 16 KiB, or of at most one picture once the picture's own prefix passed. A
/// frame the host does not take (an unknown type, a picture over the rates) is
/// counted off and never held.
///
/// The decoder is a value with no clock of its own: `feed` is given the time
/// the bytes arrived.
public struct MediaBridgeDecoder: Sendable {
    private enum Phase: Sendable {
        case header
        case payload(Target)
        /// A frame the host does not take: this many of its bytes are still to
        /// come.
        case skip(remaining: Int)
        case failed
    }

    private struct Target: Sendable {
        var type: UInt8
        var total: Int
        /// ARTWORK only: the first 8 bytes were checked and the picture taken.
        var artworkTaken = false
    }

    private var phase = Phase.header
    private var header: [UInt8] = []
    private var payload: [UInt8] = []
    private var helloSeen = false
    private let requestedVersion: Int
    private var frames = MediaBridgeProtocol.frameBucket
    private var nows = MediaBridgeProtocol.nowBucket
    private var bytes = MediaBridgeProtocol.byteBucket
    private var unknown = MediaBridgeProtocol.unknownBucket
    private var artwork = ArtworkRates()
    /// The time the first byte of the frame being read arrived.
    public private(set) var frameStartedAt: Double?
    public private(set) var failure: MediaBridgeViolation?

    public init(requestedVersion: Int = MediaBridgeProtocol.version) {
        self.requestedVersion = requestedVersion
        header.reserveCapacity(MediaBridgeProtocol.headerSize)
    }

    /// HELLO has come.
    public var sawHello: Bool { helloSeen }

    /// A frame has begun and is not complete: bytes are owed.
    public var isMidFrame: Bool {
        switch phase {
        case .header: !header.isEmpty
        case .payload, .skip: true
        case .failed: false
        }
    }

    /// The bytes the decoder holds, which never exceed the largest frame.
    public var bufferedBytes: Int { header.count + payload.count }

    /// Takes the next bytes of the stream, which arrived at `now` (seconds on a
    /// clock that does not go back), and returns the frames they completed.
    /// Throws, once, what broke the protocol; the decoder then holds nothing
    /// and every later call throws the same.
    public mutating func feed(_ chunk: Data, at now: Double) throws -> [MediaBridgeEvent] {
        let fed = feedKeepingEvents(chunk, at: now)
        if let violation = fed.violation { throw violation }
        return fed.events
    }

    /// As `feed`, but the frames the chunk completed before it broke the
    /// protocol come back with the violation, and none is lost: what the tool
    /// said before its error is owed to whoever waited for it, however its
    /// bytes were cut into chunks.
    public mutating func feedKeepingEvents(
        _ chunk: Data, at now: Double
    ) -> (events: [MediaBridgeEvent], violation: MediaBridgeViolation?) {
        if let failure { return ([], failure) }
        var events: [MediaBridgeEvent] = []
        do {
            try chunk.withUnsafeBytes { (raw: UnsafeRawBufferPointer) in
                var offset = 0
                while offset < raw.count {
                    switch phase {
                    case .header:
                        if header.isEmpty { frameStartedAt = now }
                        let take = min(MediaBridgeProtocol.headerSize - header.count, raw.count - offset)
                        header.append(contentsOf: UnsafeRawBufferPointer(rebasing: raw[offset..<(offset + take)]))
                        offset += take
                        if header.count == MediaBridgeProtocol.headerSize { try beginFrame(at: now, into: &events) }
                    case .payload(let target):
                        // A picture's pixels are not taken before its prefix is checked.
                        let wanted = target.type == MediaBridgeProtocol.FrameType.artwork && !target.artworkTaken
                            ? 8 : target.total
                        let take = min(wanted - payload.count, raw.count - offset)
                        payload.append(contentsOf: UnsafeRawBufferPointer(rebasing: raw[offset..<(offset + take)]))
                        offset += take
                        if target.type == MediaBridgeProtocol.FrameType.artwork, !target.artworkTaken,
                           payload.count >= 8 {
                            try checkPicture(target, at: now, into: &events)
                        }
                        if case .payload = phase, payload.count == target.total {
                            try completePayload(target, into: &events)
                        }
                    case .skip(let remaining):
                        let take = min(remaining, raw.count - offset)
                        offset += take
                        phase = take == remaining ? .header : .skip(remaining: remaining - take)
                        if take == remaining { endFrame() }
                    case .failed:
                        throw failure ?? MediaBridgeViolation.stalled
                    }
                }
            }
        } catch {
            let violation = error as? MediaBridgeViolation ?? .stalled
            fail(violation)
            return (events, violation)
        }
        return (events, nil)
    }

    /// The stream broke a rule outside the bytes (a frame that did not
    /// complete in time): the decoder is closed the same way.
    public mutating func fail(_ violation: MediaBridgeViolation) {
        failure = failure ?? violation
        phase = .failed
        header = []
        payload = []
        frameStartedAt = nil
    }

    // MARK: A frame's header

    private mutating func beginFrame(at now: Double, into events: inout [MediaBridgeEvent]) throws {
        // The bound on the magic and the reserved byte.
        guard header[0] == MediaBridgeProtocol.magic0, header[1] == MediaBridgeProtocol.magic1 else {
            throw MediaBridgeViolation.badMagic
        }
        guard header[3] == 0 else { throw MediaBridgeViolation.badReserved }
        let type = header[2]
        let announced = UInt32(header[4]) | UInt32(header[5]) << 8 | UInt32(header[6]) << 16 | UInt32(header[7]) << 24
        header.removeAll(keepingCapacity: true)
        // The bound on the payload, before anything is allocated or read: 16 KiB
        // for every type but ARTWORK, whose largest is one picture of 512 by 512.
        let limit = type == MediaBridgeProtocol.FrameType.artwork
            ? MediaBridgeProtocol.maxArtworkPayload : MediaBridgeProtocol.maxPayload
        guard announced <= UInt32(limit) else {
            throw MediaBridgeViolation.payloadTooLarge(type: type, length: announced)
        }
        let length = Int(announced)
        // HELLO is first, and once.
        if !helloSeen, type != MediaBridgeProtocol.FrameType.hello { throw MediaBridgeViolation.helloMissing }
        if helloSeen, type == MediaBridgeProtocol.FrameType.hello { throw MediaBridgeViolation.helloRepeated }
        // The layout's size bounds of the types the host knows.
        switch type {
        case MediaBridgeProtocol.FrameType.hello:
            guard length == 8 else { throw MediaBridgeViolation.layout(type: type) }
        case MediaBridgeProtocol.FrameType.now:
            guard length >= 5 else { throw MediaBridgeViolation.layout(type: type) }
        case MediaBridgeProtocol.FrameType.artwork:
            guard length >= 8 else { throw MediaBridgeViolation.layout(type: type) }
        case MediaBridgeProtocol.FrameType.result:
            guard length == 5 else { throw MediaBridgeViolation.layout(type: type) }
        default:
            break
        }
        // What the stream may cost: frames and bytes of every kind, charged for
        // the whole frame as it is announced.
        guard frames.take(1, at: now) else { throw MediaBridgeViolation.flood(.frames) }
        if type == MediaBridgeProtocol.FrameType.now {
            guard nows.take(1, at: now) else { throw MediaBridgeViolation.flood(.nowFrames) }
        }
        guard bytes.take(Double(MediaBridgeProtocol.headerSize + length), at: now) else {
            throw MediaBridgeViolation.flood(.bytes)
        }
        switch type {
        case MediaBridgeProtocol.FrameType.hello, MediaBridgeProtocol.FrameType.now,
             MediaBridgeProtocol.FrameType.artwork, MediaBridgeProtocol.FrameType.result:
            payload.removeAll(keepingCapacity: false)
            payload.reserveCapacity(type == MediaBridgeProtocol.FrameType.artwork ? 8 : length)
            phase = .payload(Target(type: type, total: length))
        default:
            // A later version's frame: skipped within its bound, and only a few.
            guard unknown.take(1, at: now) else { throw MediaBridgeViolation.flood(.unknownFrames) }
            events.append(.skipped(type: type))
            if length == 0 {
                endFrame()
            } else {
                phase = .skip(remaining: length)
            }
        }
    }

    private mutating func endFrame() {
        frameStartedAt = nil
        phase = .header
    }

    // MARK: A picture's prefix

    /// The first 8 bytes of an ARTWORK are in: the id, the sides and the
    /// length are checked before one pixel byte is held, and the host's rates
    /// then decide whether the pixels are taken or counted off.
    private mutating func checkPicture(
        _ target: Target, at now: Double, into events: inout [MediaBridgeEvent]
    ) throws {
        let id = UInt32(payload[0]) | UInt32(payload[1]) << 8 | UInt32(payload[2]) << 16 | UInt32(payload[3]) << 24
        let width = Int(payload[4]) | Int(payload[5]) << 8
        let height = Int(payload[6]) | Int(payload[7]) << 8
        // The bound on the id and on the sides.
        guard id != 0 else { throw MediaBridgeViolation.artwork(.id) }
        guard (1...MediaBridgeProtocol.maxArtworkSide).contains(width),
              (1...MediaBridgeProtocol.maxArtworkSide).contains(height)
        else { throw MediaBridgeViolation.artwork(.side) }
        // The bound on the length: 8 + width * height * 4, exactly. Both sides
        // are at most 512 here, and the arithmetic still reports an overflow.
        let (area, overflowArea) = width.multipliedReportingOverflow(by: height)
        let (pixels, overflowPixels) = area.multipliedReportingOverflow(by: 4)
        let (expected, overflowTotal) = pixels.addingReportingOverflow(8)
        guard !overflowArea, !overflowPixels, !overflowTotal, expected == target.total else {
            throw MediaBridgeViolation.artwork(.length)
        }
        if artwork.admit(bytes: target.total, at: now) {
            payload.reserveCapacity(target.total)
            phase = .payload(Target(type: target.type, total: target.total, artworkTaken: true))
        } else {
            // The rates of a picture: counted off unread, and the icon stands.
            payload = []
            events.append(.artworkRefused)
            let remaining = target.total - 8
            if remaining > 0 {
                // What was held of it past the prefix is dropped with the rest.
                phase = .skip(remaining: remaining)
            } else {
                endFrame()
            }
        }
    }

    // MARK: A payload

    private mutating func completePayload(_ target: Target, into events: inout [MediaBridgeEvent]) throws {
        let held = payload
        payload = []
        endFrame()
        var reader = PayloadReader(bytes: held, type: target.type)
        switch target.type {
        case MediaBridgeProtocol.FrameType.hello:
            let version = Int(try reader.u16())
            let side = Int(try reader.u16())
            let flags = try reader.u32()
            try reader.finish()
            guard version == requestedVersion else { throw MediaBridgeViolation.helloVersion(version) }
            helloSeen = true
            events.append(.hello(MediaBridgeHello(version: version, artworkSide: side, flags: flags)))
        case MediaBridgeProtocol.FrameType.now:
            events.append(.now(try Self.now(from: &reader)))
        case MediaBridgeProtocol.FrameType.artwork:
            let id = try reader.u32()
            let width = Int(try reader.u16())
            let height = Int(try reader.u16())
            let pixels = Data(held[8...])
            events.append(.artwork(MediaBridgeArtwork(id: id, width: width, height: height, rgba: pixels)))
        case MediaBridgeProtocol.FrameType.result:
            let id = try reader.u32()
            guard let status = MediaBridgeResult.Status(rawValue: try reader.u8()) else {
                throw MediaBridgeViolation.field(.resultStatus)
            }
            try reader.finish()
            events.append(.result(MediaBridgeResult(commandID: id, status: status)))
        default:
            break
        }
    }

    private static func now(from reader: inout PayloadReader) throws -> MediaBridgeNow {
        let serial = try reader.u32()
        let present = try reader.u8()
        // The bound on `present`: 0 or 1; 0 ends the payload.
        switch present {
        case 0:
            try reader.finish()
            return MediaBridgeNow(serial: serial, session: nil)
        case 1:
            break
        default:
            throw MediaBridgeViolation.field(.present)
        }
        let package = try reader.package()
        let state = Int(try reader.u8())
        guard state <= MediaBridgeProtocol.maxState else { throw MediaBridgeViolation.field(.state) }
        let position = try reader.i64()
        guard position == -1 || (0...MediaBridgeProtocol.maxMs).contains(position) else {
            throw MediaBridgeViolation.field(.position)
        }
        let speed = try reader.f32()
        guard speed.isFinite, abs(speed) <= MediaBridgeProtocol.maxSpeed else {
            throw MediaBridgeViolation.field(.speed)
        }
        let actions = try reader.u64()
        let usage = Int(try reader.u16())
        let contentType = Int(try reader.u16())
        let playbackType = Int(try reader.u8())
        guard playbackType <= 2 else { throw MediaBridgeViolation.field(.playbackType) }
        let title = try reader.string()
        let artist = try reader.string()
        let album = try reader.string()
        let duration = try reader.i64()
        guard duration == -1 || (1...MediaBridgeProtocol.maxMs).contains(duration) else {
            throw MediaBridgeViolation.field(.duration)
        }
        let artworkID = try reader.u32()
        try reader.finish()
        return MediaBridgeNow(
            serial: serial,
            session: MediaBridgeNow.Playing(
                package: package, state: state, positionMs: position, speed: speed, actions: actions,
                usage: usage, contentType: contentType, playbackType: playbackType, title: title,
                artist: artist, album: album, durationMs: duration, artworkID: artworkID))
    }
}

/// The host's rates on pictures: at most `hostArtworkPicturesPerMinute` and
/// `hostArtworkBytesPerMinute` in any 60 s, counted as they arrive, with no
/// minimum gap between two; and none for the 60 s after a refusal.
struct ArtworkRates: Sendable {
    private var window: [(at: Double, bytes: Int)] = []
    private var refusedUntil = -Double.infinity

    /// Whether a picture of `bytes` payload bytes arriving at `now` is taken.
    mutating func admit(bytes: Int, at now: Double) -> Bool {
        if now < refusedUntil { return false }
        window.removeAll { now - $0.at >= 60 }
        let held = window.reduce(0) { $0 + $1.bytes }
        if window.count + 1 > MediaBridgeProtocol.hostArtworkPicturesPerMinute
            || held + bytes > MediaBridgeProtocol.hostArtworkBytesPerMinute {
            refusedUntil = now + MediaBridgeProtocol.artworkRefusalWindow
            return false
        }
        window.append((now, bytes))
        return true
    }
}

// MARK: - A payload's fields

/// Reads a payload's fields in order and says `layout` when one is missing and
/// when bytes remain. Nothing here traps: every read looks at what is left.
private struct PayloadReader {
    let bytes: [UInt8]
    let type: UInt8
    private var offset = 0

    init(bytes: [UInt8], type: UInt8) {
        self.bytes = bytes
        self.type = type
    }

    private mutating func take(_ count: Int) throws -> Range<Int> {
        guard count >= 0, count <= bytes.count - offset else { throw MediaBridgeViolation.layout(type: type) }
        defer { offset += count }
        return offset..<(offset + count)
    }

    mutating func u8() throws -> UInt8 { bytes[try take(1).lowerBound] }

    mutating func u16() throws -> UInt16 {
        let range = try take(2)
        return UInt16(bytes[range.lowerBound]) | UInt16(bytes[range.lowerBound + 1]) << 8
    }

    mutating func u32() throws -> UInt32 {
        let range = try take(4)
        var value: UInt32 = 0
        for index in 0..<4 { value |= UInt32(bytes[range.lowerBound + index]) << (8 * UInt32(index)) }
        return value
    }

    mutating func u64() throws -> UInt64 {
        let range = try take(8)
        var value: UInt64 = 0
        for index in 0..<8 { value |= UInt64(bytes[range.lowerBound + index]) << (8 * UInt64(index)) }
        return value
    }

    mutating func i64() throws -> Int64 { Int64(bitPattern: try u64()) }
    mutating func f32() throws -> Float { Float(bitPattern: try u32()) }

    /// A string of at most 1024 bytes of well-formed UTF-8.
    mutating func string() throws -> String {
        let length = Int(try u16())
        // The bound on a string's length.
        guard length <= MediaBridgeProtocol.maxString else { throw MediaBridgeViolation.text(.tooLong) }
        let range = try take(length)
        let slice = bytes[range]
        // The bound on a string's encoding.
        guard StrictUTF8.isValid(slice) else { throw MediaBridgeViolation.text(.invalidUTF8) }
        return String(decoding: slice, as: UTF8.self)
    }

    /// A package name: at most 255 bytes of ASCII in the package grammar.
    mutating func package() throws -> String {
        let length = Int(try u16())
        // The bound on a package name's length.
        guard length >= 1, length <= MediaBridgeProtocol.maxPackage else { throw MediaBridgeViolation.package }
        let range = try take(length)
        let slice = bytes[range]
        guard slice.allSatisfy({ $0 < 0x80 }) else { throw MediaBridgeViolation.package }
        let name = String(decoding: slice, as: UTF8.self)
        // The grammar is `MediaSession`'s, the one the commands and the icon
        // lookup rely on.
        guard MediaSession.isPackageName(name) else { throw MediaBridgeViolation.package }
        return name
    }

    /// Nothing may follow the last field.
    func finish() throws {
        guard offset == bytes.count else { throw MediaBridgeViolation.layout(type: type) }
    }
}
