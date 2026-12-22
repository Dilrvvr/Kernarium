// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// One frame of the clipboard wire on vsock 5562, between the host, which
/// connects, and the relay in the Android image, which listens. Every number
/// is little endian. A frame is a 44-byte header and, for `set` and `clip`
/// only, a body ([`ClipboardProtocol`] has the layout; the golden frames the
/// guest's builder reads are `tests/unit/andarium/fixtures/clipboard-golden-frames.txt`).
public struct ClipboardFrame: Equatable, Sendable {
    public enum Kind: UInt8, CaseIterable, Sendable {
        // Host to guest.
        case helloH = 1
        case set = 2
        case mark = 3
        // Guest to host.
        case helloG = 17
        case state = 18
        case clip = 19
        case notice = 20
        case ack = 21
        case markEcho = 22

        public var direction: ClipboardProtocol.Direction { rawValue < 16 ? .toGuest : .toHost }
        /// Only `set` and `clip` carry a body.
        public var hasBody: Bool { self == .set || self == .clip }

        /// The flag bits a frame of this kind may set.
        public var validFlags: Flags {
            switch self {
            case .set: [.sensitive, .hasHTML, .based]
            case .clip: [.sensitive, .hasHTML, .reconcile, .release]
            case .notice: [.reconcile, .deferred]
            case .ack: [.applied]
            case .helloH, .mark, .helloG, .state, .markEcho: []
            }
        }
    }

    public struct Flags: OptionSet, Sendable {
        public let rawValue: UInt16
        public init(rawValue: UInt16) { self.rawValue = rawValue }

        /// SET and CLIP: the clip is marked sensitive (`EXTRA_IS_SENSITIVE`).
        public static let sensitive = Flags(rawValue: 1 << 0)
        /// SET and CLIP: the body carries HTML after the plain text.
        public static let hasHTML = Flags(rawValue: 1 << 1)
        /// ACK: the SET was applied.
        public static let applied = Flags(rawValue: 1 << 2)
        /// CLIP and NOTICE: the monitor's report after HELLO_H.
        public static let reconcile = Flags(rawValue: 1 << 3)
        /// SET: `ref` is the host's androidSeq when it sent the SET.
        public static let based = Flags(rawValue: 1 << 4)
        /// NOTICE: the content of a copy made while eligible, held back because Android is not eligible.
        public static let deferred = Flags(rawValue: 1 << 5)
        /// CLIP: held-back content, sent when Android is eligible again.
        public static let release = Flags(rawValue: 1 << 6)
    }

    /// What the monitor says about Android (guest frames).
    public enum Eligibility: UInt8, Sendable {
        case eligible = 0
        case locked = 1
        case setup = 2
        case switching = 3
        case ineligible = 4
    }

    /// The state of the foreground user's clip (guest frames).
    public enum ClipState: UInt8, Sendable {
        case empty = 0
        case text = 1
        case other = 2
    }

    /// Why a NOTICE or a refused ACK says what it says.
    public enum Reason: UInt8, Sendable {
        case cleared = 1
        case notText = 2
        case tooLarge = 3
        case locked = 4
        case setup = 5
        case switching = 6
        case ineligible = 7
        case bridge = 8
        /// A refused ACK only: Android's clipboard changed since the SET's `ref`.
        case newer = 9
    }

    /// The text of a `set` or a `clip`.
    public struct Body: Equatable, Sendable {
        public var plain: String
        public var html: String?

        public init(plain: String, html: String? = nil) {
            self.plain = plain
            self.html = html
        }

        /// UTF-16 code units across both representations, which the cap counts.
        public var utf16Count: Int { plain.utf16.count + (html?.utf16.count ?? 0) }
        public var withinCap: Bool { utf16Count <= ClipboardProtocol.maximumUTF16 }
    }

    public var kind: Kind
    public var flags: Flags
    public var epoch: UInt64
    public var session: UInt64
    public var id: UInt64
    public var ref: UInt64
    public var elig: Eligibility
    public var clip: ClipState
    public var reason: Reason?
    public var body: Body?

    public init(
        kind: Kind, flags: Flags = [], epoch: UInt64, session: UInt64, id: UInt64 = 0, ref: UInt64 = 0,
        elig: Eligibility = .eligible, clip: ClipState = .empty, reason: Reason? = nil, body: Body? = nil
    ) {
        self.kind = kind
        self.flags = flags
        self.epoch = epoch
        self.session = session
        self.id = id
        self.ref = ref
        self.elig = elig
        self.clip = clip
        self.reason = reason
        self.body = body
    }

    // MARK: Host frames

    /// The host's first frame on a connection, which answers HELLO_G.
    public static func helloH(epoch: UInt64, session: UInt64) -> ClipboardFrame {
        ClipboardFrame(kind: .helloH, epoch: epoch, session: session)
    }

    /// Text for Android's clipboard. A `based` SET carries `androidSeq` as its `ref`.
    public static func set(
        epoch: UInt64, session: UInt64, id: UInt64, body: Body, basedOn androidSeq: UInt64? = nil,
        sensitive: Bool = false
    ) -> ClipboardFrame {
        var flags: Flags = []
        if sensitive { flags.insert(.sensitive) }
        if body.html != nil { flags.insert(.hasHTML) }
        if androidSeq != nil { flags.insert(.based) }
        return ClipboardFrame(
            kind: .set, flags: flags, epoch: epoch, session: session, id: id, ref: androidSeq ?? 0, body: body)
    }

    public static func mark(epoch: UInt64, session: UInt64, n: UInt64) -> ClipboardFrame {
        ClipboardFrame(kind: .mark, epoch: epoch, session: session, id: n)
    }

    // MARK: Guest frames

    public static func helloG(
        epoch: UInt64, session: UInt64, seq: UInt64, eligGen: UInt64, elig: Eligibility, clip: ClipState
    ) -> ClipboardFrame {
        ClipboardFrame(
            kind: .helloG, epoch: epoch, session: session, id: seq, ref: eligGen, elig: elig, clip: clip)
    }

    public static func state(
        epoch: UInt64, session: UInt64, seq: UInt64, eligGen: UInt64, elig: Eligibility, clip: ClipState
    ) -> ClipboardFrame {
        ClipboardFrame(
            kind: .state, epoch: epoch, session: session, id: seq, ref: eligGen, elig: elig, clip: clip)
    }

    public static func clip(
        epoch: UInt64, session: UInt64, seq: UInt64, body: Body, flags extra: Flags = []
    ) -> ClipboardFrame {
        var flags = extra
        if body.html != nil { flags.insert(.hasHTML) }
        return ClipboardFrame(
            kind: .clip, flags: flags, epoch: epoch, session: session, id: seq, clip: .text, body: body)
    }

    public static func notice(
        epoch: UInt64, session: UInt64, seq: UInt64, reason: Reason, clip: ClipState, flags: Flags = []
    ) -> ClipboardFrame {
        ClipboardFrame(
            kind: .notice, flags: flags, epoch: epoch, session: session, id: seq, clip: clip, reason: reason)
    }

    /// An applied ACK has no reason; a refused one has.
    public static func ack(
        epoch: UInt64, session: UInt64, seq: UInt64, answering setID: UInt64, reason: Reason?, clip: ClipState
    ) -> ClipboardFrame {
        ClipboardFrame(
            kind: .ack, flags: reason == nil ? [.applied] : [], epoch: epoch, session: session, id: seq,
            ref: setID, clip: clip, reason: reason)
    }

    public static func markEcho(epoch: UInt64, session: UInt64, seq: UInt64, n: UInt64) -> ClipboardFrame {
        ClipboardFrame(kind: .markEcho, epoch: epoch, session: session, id: seq, ref: n)
    }

    // MARK: Encoding

    /// The frame as it goes on the wire, length field included. It throws for a
    /// frame that no end may send.
    public func encoded() throws(ClipboardProtocol.Failure) -> [UInt8] {
        try validate()
        var body: [UInt8] = []
        if let text = self.body {
            body.reserveCapacity(4 + text.plain.utf8.count + (text.html?.utf8.count ?? 0))
            ClipboardProtocol.append(UInt32(text.plain.utf8.count), to: &body)
            body.append(contentsOf: text.plain.utf8)
            if let html = text.html { body.append(contentsOf: html.utf8) }
        }
        let length = ClipboardProtocol.minimumLength + body.count
        guard length <= ClipboardProtocol.maximumLength else { throw .length }
        var bytes: [UInt8] = []
        bytes.reserveCapacity(4 + length)
        ClipboardProtocol.append(UInt32(length), to: &bytes)
        bytes.append(ClipboardProtocol.version)
        bytes.append(kind.rawValue)
        bytes.append(UInt8(flags.rawValue & 0xff))
        bytes.append(UInt8(flags.rawValue >> 8))
        ClipboardProtocol.append(epoch, to: &bytes)
        ClipboardProtocol.append(session, to: &bytes)
        ClipboardProtocol.append(id, to: &bytes)
        ClipboardProtocol.append(ref, to: &bytes)
        bytes.append(elig.rawValue)
        bytes.append(clip.rawValue)
        bytes.append(reason?.rawValue ?? 0)
        bytes.append(0)
        bytes.append(contentsOf: body)
        return bytes
    }

    /// What every frame of the wire must satisfy, whoever sends or reads it.
    func validate() throws(ClipboardProtocol.Failure) {
        guard flags.isSubset(of: kind.validFlags) else { throw .flags }
        if kind.direction == .toGuest {
            guard elig == .eligible else { throw .elig }
            guard clip == .empty else { throw .clip }
        }
        switch kind {
        case .notice:
            guard let reason, reason != .newer else { throw .reason }
        case .ack:
            if flags.contains(.applied) {
                guard reason == nil else { throw .reason }
            } else {
                guard reason != nil else { throw .reason }
            }
        default:
            guard reason == nil else { throw .reason }
        }
        guard epoch != 0, session != 0 else { throw .identity }
        if kind.hasBody {
            guard let body else { throw .body }
            guard flags.contains(.hasHTML) == (body.html != nil) else { throw .flags }
            if body.html != nil, body.plain.isEmpty { throw .htmlWithoutText }
        } else {
            guard body == nil else { throw .body }
        }
    }
}

/// The clipboard wire's layout and limits, and the reading of frames.
///
/// A frame is a `uint32` length (the bytes after it), `uint8` version (1),
/// `uint8` kind, `uint16` flags, `uint64` epoch, session, id and ref, `uint8`
/// elig, clip and reason and a reserved 0, which is 44 bytes; then, for `set`
/// and `clip`, a `uint32` plain-text length, the plain text as UTF-8 and, when
/// the has-HTML flag is set, the HTML as UTF-8 to the end of the frame.
///
/// A frame that breaks the format is a protocol error: the owner closes the
/// connection, and the frames that came before it still count.
public enum ClipboardProtocol {
    public static let port: UInt32 = 5562
    public static let version: UInt8 = 1
    /// The header's size, length field included.
    public static let headerSize = 44
    /// The smallest length: the header less its length field.
    public static let minimumLength = 40
    /// The bytes of text (plain plus HTML) a frame may carry: 131,072 UTF-16
    /// code units at 3 bytes each.
    public static let maximumBodyBytes = 393_216
    /// The largest length: the header, the plain-text length and the text.
    public static let maximumLength = minimumLength + 4 + maximumBodyBytes
    /// UTF-16 code units across both representations.
    public static let maximumUTF16 = 131_072

    /// The way a frame travels.
    public enum Direction: Sendable {
        case toGuest
        case toHost
    }

    /// Why bytes are not a frame; the names are the reasons of the golden
    /// fixture's `reject` lines (and `cap`, which it describes in words).
    public enum Failure: Error, Equatable, Sendable {
        case length
        case version
        case kind
        case flags
        case reserved
        case elig
        case clip
        case reason
        case identity
        case body
        case utf8
        case htmlWithoutText
        /// A CLIP above the code-unit cap, which the guest never sends.
        case cap
    }

    // MARK: Reading

    /// The length a frame's first 4 bytes declare, checked against the bounds
    /// before anything is allocated for the frame.
    public static func parseLength(_ bytes: some Collection<UInt8>) throws(Failure) -> Int {
        let first = Array(bytes.prefix(4))
        precondition(first.count == 4, "a length field is 4 bytes")
        let length = Int(uint32(first, 0))
        guard length >= minimumLength, length <= maximumLength else { throw .length }
        return length
    }

    /// The frame in one whole message, length field included.
    public static func decode(_ message: some Collection<UInt8>, direction: Direction) throws(Failure) -> ClipboardFrame
    {
        let bytes = Array(message)
        guard bytes.count >= 4 else { throw .length }
        let length = try parseLength(bytes)
        guard bytes.count == 4 + length else { throw .length }
        guard bytes[4] == version else { throw .version }
        guard let kind = ClipboardFrame.Kind(rawValue: bytes[5]), kind.direction == direction else { throw .kind }
        if !kind.hasBody, length != minimumLength { throw .length }
        let flags = ClipboardFrame.Flags(rawValue: uint16(bytes, 6))
        guard flags.isSubset(of: kind.validFlags) else { throw .flags }
        guard bytes[43] == 0 else { throw .reserved }
        guard let elig = ClipboardFrame.Eligibility(rawValue: bytes[40]) else { throw .elig }
        guard let clip = ClipboardFrame.ClipState(rawValue: bytes[41]) else { throw .clip }
        let reason = bytes[42] == 0 ? nil : ClipboardFrame.Reason(rawValue: bytes[42])
        if bytes[42] != 0, reason == nil { throw .reason }
        var frame = ClipboardFrame(
            kind: kind, flags: flags, epoch: uint64(bytes, 8), session: uint64(bytes, 16), id: uint64(bytes, 24),
            ref: uint64(bytes, 32), elig: elig, clip: clip, reason: reason)
        if kind.hasBody { frame.body = try body(bytes, hasHTML: flags.contains(.hasHTML)) }
        try frame.validate()
        if frame.kind == .clip, let text = frame.body, !text.withinCap { throw .cap }
        return frame
    }

    private static func body(_ bytes: [UInt8], hasHTML: Bool) throws(Failure) -> ClipboardFrame.Body {
        let start = headerSize
        guard bytes.count >= start + 4 else { throw .body }
        let plainLength = Int(uint32(bytes, start))
        let plainStart = start + 4
        guard plainLength <= bytes.count - plainStart else { throw .body }
        let plainEnd = plainStart + plainLength
        if !hasHTML, plainEnd != bytes.count { throw .body }
        guard let plain = String(validating: bytes[plainStart..<plainEnd], as: UTF8.self) else { throw .utf8 }
        var html: String?
        if hasHTML {
            guard let text = String(validating: bytes[plainEnd...], as: UTF8.self) else { throw .utf8 }
            html = text
        }
        return ClipboardFrame.Body(plain: plain, html: html)
    }

    // MARK: Integers

    static func append(_ value: UInt32, to bytes: inout [UInt8]) {
        for shift in stride(from: 0, to: 32, by: 8) { bytes.append(UInt8((value >> UInt32(shift)) & 0xff)) }
    }

    static func append(_ value: UInt64, to bytes: inout [UInt8]) {
        for shift in stride(from: 0, to: 64, by: 8) { bytes.append(UInt8((value >> UInt64(shift)) & 0xff)) }
    }

    private static func uint16(_ bytes: [UInt8], _ offset: Int) -> UInt16 {
        UInt16(bytes[offset]) | UInt16(bytes[offset + 1]) << 8
    }

    private static func uint32(_ bytes: [UInt8], _ offset: Int) -> UInt32 {
        (0..<4).reduce(0) { $0 | UInt32(bytes[offset + $1]) << UInt32(8 * $1) }
    }

    private static func uint64(_ bytes: [UInt8], _ offset: Int) -> UInt64 {
        (0..<8).reduce(0) { $0 | UInt64(bytes[offset + $1]) << UInt64(8 * $1) }
    }
}

/// The frames that arrive on a byte stream, in any pieces; whole frames come
/// out in order. A frame that breaks the format ends the stream's use.
public struct ClipboardFrameReader: Sendable {
    public struct Output: Sendable {
        public var frames: [ClipboardFrame] = []
        public var failure: ClipboardProtocol.Failure?
    }

    public let direction: ClipboardProtocol.Direction
    private var buffer: [UInt8] = []

    public init(direction: ClipboardProtocol.Direction) { self.direction = direction }

    /// The start of a frame that has not all arrived.
    public var pendingByteCount: Int { buffer.count }

    public mutating func reset() { buffer.removeAll() }

    public mutating func feed(_ bytes: some Collection<UInt8>) -> Output {
        buffer.append(contentsOf: bytes)
        var output = Output()
        while buffer.count >= 4 {
            do {
                let length = try ClipboardProtocol.parseLength(buffer.prefix(4))
                guard buffer.count >= 4 + length else { return output }
                output.frames.append(try ClipboardProtocol.decode(buffer[0..<(4 + length)], direction: direction))
                buffer.removeFirst(4 + length)
            } catch {
                output.failure = error
                buffer.removeAll()
                return output
            }
        }
        return output
    }
}
