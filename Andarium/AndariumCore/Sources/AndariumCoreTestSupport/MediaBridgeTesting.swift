// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

// The guest's end of the media bridge, for tests: the frames the image's tool
// writes (as bytes, including the ones that break the rules, which the tool
// never writes), the golden frames they are checked against, and scripted
// streams, links and timers for the client. The application never links it.

/// A generator that gives the same numbers for the same seed, so that a test
/// that uses random bytes fails the same way twice.
public struct SeededGenerator: RandomNumberGenerator {
    private var state: UInt64

    public init(seed: UInt64) { state = seed }

    public mutating func next() -> UInt64 {
        state &+= 0x9E37_79B9_7F4A_7C15
        var z = state
        z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
        z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
        return z ^ (z >> 31)
    }
}

/// The fields of a NOW frame as they are on the wire: wide enough to say what
/// the tool never says.
public struct MediaBridgeNowWire: Sendable {
    public var serial: UInt32 = 0
    public var present: UInt8 = 1
    public var package: [UInt8] = Array("org.example.player".utf8)
    public var state: UInt8 = 3
    public var position: Int64 = 1000
    public var speed: Float = 1
    public var actions: UInt64 = 0x1_0F
    public var usage: UInt16 = 1
    public var contentType: UInt16 = 2
    public var playbackType: UInt8 = 1
    public var title: [UInt8] = Array("Title".utf8)
    public var artist: [UInt8] = Array("Artist".utf8)
    public var album: [UInt8] = Array("Album".utf8)
    public var duration: Int64 = 180_000
    public var artworkID: UInt32 = 0
    /// Bytes after the last field, and the length the string fields claim
    /// when they are not the bytes' own.
    public var trailing: [UInt8] = []

    public init() {}

    public init(_ now: MediaBridgeNow) {
        serial = now.serial
        guard let playing = now.session else {
            present = 0
            return
        }
        package = Array(playing.package.utf8)
        state = UInt8(playing.state)
        position = playing.positionMs
        speed = playing.speed
        actions = playing.actions
        usage = UInt16(playing.usage)
        contentType = UInt16(playing.contentType)
        playbackType = UInt8(playing.playbackType)
        title = Array(playing.title.utf8)
        artist = Array(playing.artist.utf8)
        album = Array(playing.album.utf8)
        duration = playing.durationMs
        artworkID = playing.artworkID
    }

    public func payload() -> Data {
        var data = Data()
        data.le(serial)
        data.append(present)
        if present == 1 {
            data.string(package)
            data.append(state)
            data.le(UInt64(bitPattern: position))
            data.le(speed.bitPattern)
            data.le(actions)
            data.le(usage)
            data.le(contentType)
            data.append(playbackType)
            data.string(title)
            data.string(artist)
            data.string(album)
            data.le(UInt64(bitPattern: duration))
            data.le(artworkID)
        }
        data.append(contentsOf: trailing)
        return data
    }

    public func frame() -> Data { MediaBridgeGuestFrames.frame(type: 0x02, payload: payload()) }
}

public enum MediaBridgeGuestFrames {
    /// A frame with `payload`, whatever it holds; `magic`, `reserved` and
    /// `length` are the header's, and say something else when a test wants
    /// them to.
    public static func frame(
        type: UInt8, payload: Data, magic: (UInt8, UInt8) = (0x4B, 0x4D), reserved: UInt8 = 0,
        length: UInt32? = nil
    ) -> Data {
        var data = Data([magic.0, magic.1, type, reserved])
        data.le(length ?? UInt32(payload.count))
        data.append(payload)
        return data
    }

    public static func hello(version: UInt16 = 1, side: UInt16 = 512, flags: UInt32 = 0) -> Data {
        var payload = Data()
        payload.le(version)
        payload.le(side)
        payload.le(flags)
        return frame(type: 0x01, payload: payload)
    }

    public static func now(_ now: MediaBridgeNow) -> Data { MediaBridgeNowWire(now).frame() }

    /// A picture's frame. `pixels` is the number of pixel bytes it carries,
    /// which is `width * height * 4` unless a test says otherwise.
    public static func artwork(id: UInt32, width: UInt16, height: UInt16, pixels: Int? = nil, fill: UInt8 = 0x7F) -> Data {
        var payload = Data()
        payload.le(id)
        payload.le(width)
        payload.le(height)
        payload.append(Data(repeating: fill, count: pixels ?? Int(width) * Int(height) * 4))
        return frame(type: 0x03, payload: payload)
    }

    public static func result(id: UInt32, status: UInt8) -> Data {
        var payload = Data()
        payload.le(id)
        payload.append(status)
        return frame(type: 0x04, payload: payload)
    }
}

extension Data {
    fileprivate mutating func le<T: FixedWidthInteger>(_ value: T) {
        for index in 0..<MemoryLayout<T>.size { append(UInt8(truncatingIfNeeded: value >> (8 * index))) }
    }

    fileprivate mutating func string(_ bytes: [UInt8]) {
        le(UInt16(truncatingIfNeeded: bytes.count))
        append(contentsOf: bytes)
    }
}

// MARK: - The golden frames

/// One line of `tests/unit/andarium/fixtures/media-bridge-golden-frames.txt`.
public struct MediaBridgeVector: Sendable {
    public var name: String
    public var fields: [String: String]
    public var bytes: Data
    /// The comment above the vector.
    public var comment: String

    public var kind: String { String(name.prefix { $0 != "-" }) }

    /// A text field: the hex of its UTF-8, `-` for none.
    private func text(_ key: String) -> String {
        guard let hex = fields[key], hex != "-" else { return "" }
        return String(decoding: MediaBridgeGolden.bytes(hex: hex), as: UTF8.self)
    }

    private func int<T: FixedWidthInteger>(_ key: String, as: T.Type = T.self) -> T {
        T(fields[key] ?? "0") ?? 0
    }

    public func hello() -> MediaBridgeHello {
        MediaBridgeHello(version: int("version"), artworkSide: int("side"), flags: int("flags"))
    }

    public func now() -> MediaBridgeNow {
        let serial: UInt32 = int("serial")
        guard int("present", as: Int.self) == 1 else { return MediaBridgeNow(serial: serial, session: nil) }
        return MediaBridgeNow(
            serial: serial,
            session: MediaBridgeNow.Playing(
                package: fields["package"] ?? "", state: int("state"), positionMs: int("position"),
                speed: Float(fields["speed"] ?? "0") ?? 0, actions: int("actions"), usage: int("usage"),
                contentType: int("content"), playbackType: int("type"), title: text("title"),
                artist: text("artist"), album: text("album"), durationMs: int("duration"),
                artworkID: int("artwork")))
    }

    public func artwork() -> MediaBridgeArtwork {
        let width: Int = int("width")
        let height: Int = int("height")
        return MediaBridgeArtwork(id: int("id"), width: width, height: height, rgba: bytes.dropFirst(16))
    }

    public func result() -> MediaBridgeResult {
        MediaBridgeResult(commandID: int("id"), status: MediaBridgeResult.Status(rawValue: int("status")) ?? .failed)
    }

    public func command() -> MediaBridgeCommand {
        MediaBridgeCommand(
            id: int("id"), op: int("op"), argument: int("arg"), package: fields["package"] ?? "")
    }
}

public enum MediaBridgeGolden {
    public struct Missing: Error { public var name: String }

    public static func bytes(hex: String) -> [UInt8] {
        var out: [UInt8] = []
        var index = hex.startIndex
        while index < hex.endIndex {
            let next = hex.index(index, offsetBy: 2)
            out.append(UInt8(hex[index..<next], radix: 16) ?? 0)
            index = next
        }
        return out
    }

    /// Every vector of the fixture, in its order.
    public static func vectors(from file: String = #filePath) throws -> [MediaBridgeVector] {
        // .../Andarium/AndariumCore/Sources/AndariumCoreTestSupport/<this file>
        var url = URL(fileURLWithPath: file)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/media-bridge-golden-frames.txt")
        let text = try String(contentsOf: url, encoding: .utf8)
        var vectors: [MediaBridgeVector] = []
        var comment = ""
        for line in text.split(separator: "\n", omittingEmptySubsequences: false) {
            if line.hasPrefix("#") {
                comment += (comment.isEmpty ? "" : " ") + line.dropFirst().trimmingCharacters(in: .whitespaces)
                continue
            }
            guard let colon = line.firstIndex(of: ":") else {
                comment = ""
                continue
            }
            let name = String(line[..<colon])
            let rest = line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)
            var fields: [String: String] = [:]
            var hex = rest
            if let arrow = rest.range(of: " => ") {
                hex = String(rest[arrow.upperBound...])
                for token in rest[..<arrow.lowerBound].split(separator: " ") {
                    let pair = token.split(separator: "=", maxSplits: 1)
                    if pair.count == 2 { fields[String(pair[0])] = String(pair[1]) }
                }
            }
            vectors.append(MediaBridgeVector(
                name: name, fields: fields, bytes: Data(bytes(hex: hex == "-" ? "" : hex)), comment: comment))
            comment = ""
        }
        return vectors
    }

    public static func vector(_ name: String) throws -> MediaBridgeVector {
        guard let found = try vectors().first(where: { $0.name == name }) else { throw Missing(name: name) }
        return found
    }
}

// MARK: - Scripted streams, links and timers

/// A tool's stream that a test writes into and reads from.
public final class ScriptedMediaPipe: MediaBridgePipe, @unchecked Sendable {
    private let condition = NSCondition()
    private var queue: [(data: Data, receivedAt: Double?)] = []
    private var outputEnded = false
    private var endReceivedAt: Double?
    private var closed = false
    private var failure: Error?
    private var limitLog: [Duration?] = []
    private var parkedReads = 0
    private var writeLog: [Data] = []
    private var onWrite: (@Sendable (Data) -> Void)?
    private var writeError: Error?
    private var reads = 0
    /// A read that has a limit and nothing to read throws the timeout at once,
    /// where the real one would have waited for the limit.
    public var timesOutAtOnce: Bool {
        get { condition.withLock { timeouts } }
        set {
            condition.withLock {
                timeouts = newValue
                condition.broadcast()
            }
        }
    }
    private var timeouts = false

    public init() {}

    /// Bytes the tool wrote. `receivedAt` is the time the pipe says it took them (on the client's
    /// clock), which a test sets when the read that gives them is to come at another time, as a
    /// real one does when the host is kept busy between taking a message and handing it on; with
    /// none, they are stamped when they are read.
    public func feed(_ data: Data, receivedAt: Double? = nil) {
        condition.withLock {
            queue.append((data, receivedAt))
            condition.broadcast()
        }
    }

    /// The tool ends its output: a read returns nil once what was fed is read. `receivedAt` is
    /// the time of the end, as for `feed`.
    public func endOutput(receivedAt: Double? = nil) {
        condition.withLock {
            outputEnded = true
            endReceivedAt = receivedAt
            condition.broadcast()
        }
    }

    public func fail(_ error: Error) {
        condition.withLock {
            failure = error
            condition.broadcast()
        }
    }

    public var isClosed: Bool { condition.withLock { closed } }
    public var limits: [Duration?] { condition.withLock { limitLog } }
    public var written: [Data] { condition.withLock { writeLog } }
    public var readCount: Int { condition.withLock { reads } }
    /// A read is waiting for bytes and none are queued: the reader has taken everything that was
    /// fed, and what it did with the last of it is done. This is the event a test waits for to know
    /// that the client has dealt with its bytes (a count of reads cannot say it: a read is counted
    /// when it begins, which may be the one that takes the bytes).
    public var isIdle: Bool { condition.withLock { parkedReads > 0 && queue.isEmpty } }

    public func onWrite(_ handler: @escaping @Sendable (Data) -> Void) {
        condition.withLock { onWrite = handler }
    }

    public func failWrites(with error: Error?) {
        condition.withLock { writeError = error }
    }

    public func read(limit: Duration?) throws -> Data? {
        try read(limit: limit, stamp: { 0 }).data
    }

    public func read(limit: Duration?, stamp: () -> Double) throws -> MediaBridgeChunk {
        let taken: (data: Data?, receivedAt: Double?) = try condition.withLock {
            limitLog.append(limit)
            reads += 1
            // A bound of the test's own, so a client that waits for ever fails
            // the test and does not hang the run.
            let deadline = Date(timeIntervalSinceNow: 20)
            while queue.isEmpty {
                if closed { throw AdbError.guestGone }
                if let failure { throw failure }
                if outputEnded { return (nil, endReceivedAt) }
                if timeouts, limit != nil { throw MediaBridgePipeError.timedOut }
                parkedReads += 1
                let woken = condition.wait(until: deadline)
                parkedReads -= 1
                guard woken else { throw AdbError.timedOut }
            }
            let first = queue.removeFirst()
            return (first.data, first.receivedAt)
        }
        return MediaBridgeChunk(data: taken.data, receivedAt: taken.receivedAt ?? stamp())
    }

    /// The writes wait here, as a real shell's wait for the acknowledgement of
    /// the one before: until `releaseFlow`, or the test's own bound.
    public func holdFlow() {
        condition.withLock { flowHeld = true }
    }

    public func releaseFlow() {
        condition.withLock {
            flowHeld = false
            condition.broadcast()
        }
    }

    /// Writes that wait for the flow.
    public var waitingWrites: Int { condition.withLock { flowWaiters } }

    private var flowHeld = false
    private var flowWaiters = 0

    private func awaitFlow() {
        condition.lock()
        defer { condition.unlock() }
        guard flowHeld else { return }
        flowWaiters += 1
        let deadline = Date(timeIntervalSinceNow: 20)
        while flowHeld, !closed, condition.wait(until: deadline) {}
        flowWaiters -= 1
    }

    public func write(_ data: Data) throws {
        awaitFlow()
        let handler = try condition.withLock { () -> (@Sendable (Data) -> Void)? in
            if let writeError { throw writeError }
            writeLog.append(data)
            return onWrite
        }
        handler?(data)
    }

    public func write(_ data: Data, ifStillWanted admit: () -> Bool) throws -> Bool {
        awaitFlow()
        guard admit() else { return false }
        let handler = try condition.withLock { () -> (@Sendable (Data) -> Void)? in
            if let writeError { throw writeError }
            writeLog.append(data)
            return onWrite
        }
        handler?(data)
        return true
    }

    public func close() {
        condition.withLock {
            closed = true
            condition.broadcast()
        }
    }
}

/// Starts of the tool that a test scripts: each start is told its number and
/// says whether it connects to a stream or fails.
public final class ScriptedMediaLink: MediaBridgeLink, @unchecked Sendable {
    public enum Plan: Sendable {
        case stream(ScriptedMediaPipe)
        case fail(any Error)
    }

    private let lock = NSLock()
    private let decide: @Sendable (Int) -> Plan
    private var count = 0
    private var versionLog: [Int] = []

    public init(_ decide: @escaping @Sendable (Int) -> Plan) {
        self.decide = decide
    }

    public var attempts: Int { lock.withLock { count } }
    public var versions: [Int] { lock.withLock { versionLog } }

    public func makeAttempt() -> any MediaBridgeAttempt {
        let index = lock.withLock { () -> Int in
            count += 1
            return count
        }
        return ScriptedAttempt(link: self, plan: decide(index))
    }

    fileprivate func started(version: Int) {
        lock.withLock { versionLog.append(version) }
    }
}

private final class ScriptedAttempt: MediaBridgeAttempt, @unchecked Sendable {
    private let link: ScriptedMediaLink
    private let plan: ScriptedMediaLink.Plan

    init(link: ScriptedMediaLink, plan: ScriptedMediaLink.Plan) {
        self.link = link
        self.plan = plan
    }

    func run(version: Int, helloWithin: Double, _ body: (any MediaBridgePipe) throws -> Void) throws {
        link.started(version: version)
        switch plan {
        case .fail(let error):
            throw error
        case .stream(let pipe):
            // The real attempt closes the stream when its body ends.
            defer { pipe.close() }
            try body(pipe)
        }
    }

    func cancel() {
        if case .stream(let pipe) = plan { pipe.close() }
    }
}

/// Time that moves when the test says so.
public final class ManualMediaTimers: MediaBridgeTimers, @unchecked Sendable {
    private struct Entry {
        var due: Double
        var work: @Sendable () -> Void
        var id: Int
    }

    private let lock = NSLock()
    private var current: Double
    private var entries: [Entry] = []
    private var nextID = 0

    public init(start: Double = 1000) { current = start }

    public func now() -> Double { lock.withLock { current } }

    public func schedule(after seconds: Double, _ work: @escaping @Sendable () -> Void) -> @Sendable () -> Void {
        let id = lock.withLock { () -> Int in
            nextID += 1
            entries.append(Entry(due: current + max(seconds, 0), work: work, id: nextID))
            return nextID
        }
        return { [weak self] in
            self?.lock.withLock { self?.entries.removeAll { $0.id == id } }
        }
    }

    /// Timers waiting.
    public var pending: Int { lock.withLock { entries.count } }

    /// Moves time on and runs what falls due, in order.
    public func advance(by seconds: Double) {
        let target = lock.withLock { current + seconds }
        while true {
            let next = lock.withLock { () -> Entry? in
                guard let entry = entries.filter({ $0.due <= target }).min(by: { $0.due < $1.due }) else { return nil }
                entries.removeAll { $0.id == entry.id }
                current = max(current, entry.due)
                return entry
            }
            guard let next else { break }
            next.work()
        }
        lock.withLock { current = target }
    }
}
